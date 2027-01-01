/// Selects project ONNX definitions for graph inspection and conversion.
#define ONNX_NAMESPACE mmltk_onnx
#include "precision_graph.h"
#include "graph/onnx_graph.h"
#include "graph/onnx_metadata.h"
#include "common/math/checked_arithmetic.h"
#include "common/types/string_utils.h"
#include <onnx/shape_inference/implementation.h>
#include "backend/models/rfdetr/core/class_layout.h"
#include "backend/models/rfdetr/contract/output_roles.h"
#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace mmltk::backend::models::rfdetr::precision {
const Value& image_input(const Graph& graph) {
  if (!graph.input_size())
    throw std::invalid_argument("ONNX model has no graph inputs");
  Names initializers;
  for (const auto& tensor : graph.initializer())
    initializers.insert(tensor.name());
  for (const auto& input : graph.input())
    if (!initializers.contains(input.name()))
      return input;
  return graph.input(0);
}

bool encoder_region(std::string_view scope, bool native) {
  return scope.starts_with(native ? "backbone.0.encoder." : "/backbone/backbone.0/encoder/");
}

std::optional<Origin> native_origin(const Node& node) {
  std::string_view name = node.name();
  if (!name.starts_with("/native/") || !standard_domain(node.domain()))
    return {};
  name.remove_prefix(8);
  auto path = name.find('/'), kind = name.rfind('/');
  if (path == 0 || path == kind || kind == name.npos)
    return {};
  auto leaf = name.substr(kind + 1);
  if (!leaf.starts_with(node.op_type()))
    return {};
  leaf.remove_prefix(node.op_type().size());
  if (leaf.empty() || leaf.front() != '_')
    return {};
  leaf.remove_prefix(1);
  if (!common::types::parse_integer<unsigned>(leaf))
    return {};
  return Origin{name.substr(0, path), name.substr(path + 1, kind - path - 1)};
}

bool native_trace(const Model& model) {
  return std::ranges::any_of(model.metadata_props(), [](const auto& item) {
    return item.key() == native_format_key && item.value() == "1";
  });
}

namespace {
/// Checks task-specific output count and ordering against the native or upstream convention.
void check_output_order(const Graph& graph, ModelTask task, bool native) {
  std::vector<std::string_view> roles;
  RfdetrOutputSchema::visit([&]<RfdetrOutputRole>(RfdetrOutputPolicy p) {
    if (p.supports(task))
      roles.push_back(native ? p.name : p.upstream_name);
  });
  if (!native)
    std::swap(roles.at(RfdetrOutputSchema::index<RfdetrOutputRole::Boxes>()),
              roles.at(RfdetrOutputSchema::index<RfdetrOutputRole::Logits>()));
  if (std::size_t(graph.output_size()) != roles.size())
    throw std::invalid_argument("unexpected INT8 deployment output count");
  for (int i = 0; i < graph.output_size(); ++i)
    if (graph.output(i).name() != roles[i])
      throw std::invalid_argument("unexpected INT8 deployment output order at " +
                                  graph.output(i).name());
}
}  // namespace

void mark_native_trace(Model& model, ModelTask task) {
  check_output_order(model.graph(), task, true);
  append_onnx_metadata(model, native_format_key, [] { return "1"; });
}

namespace {
/// Rejects unsupported floating formats in values used to verify precision.
void require_supported_floating_type(std::int64_t type, const std::string& name) {
  if (!mmltk_onnx::TensorProto_DataType_IsValid(
          common::math::checked_cast<int>(type, "invalid ONNX tensor type")))
    throw std::invalid_argument("unknown ONNX tensor type: " + name);
  switch (type) {
    case Tensor::DOUBLE:
    case Tensor::BFLOAT16:
    case Tensor::COMPLEX64:
    case Tensor::COMPLEX128:
    case Tensor::FLOAT8E4M3FN:
    case Tensor::FLOAT8E4M3FNUZ:
    case Tensor::FLOAT8E5M2:
    case Tensor::FLOAT8E5M2FNUZ:
    case Tensor::FLOAT4E2M1:
      throw std::invalid_argument("explicit deployment requires FP32 source floating values: " +
                                  name);
  }
}

/// Metadata field carrying the deployment recipe and calibration evidence.
constexpr auto kDeploymentMetadata = "mmltk.rfdetr.deployment";

/// Determines execution precision from reachable computations, including nested graph captures. A
/// dead cast, initializer or quantization pair contributes no precision evidence.
struct NumericalGraph {
  /// Records reachable binary16 values.
  bool half = false;
  /// Records evidence of reachable quantized execution.
  bool quantized = false;
  /// Indicates a recognized quantized weight path.
  bool weighted_int8 = false;
  /// Standard operator set version used to interpret quantization operations.
  int opset{};

  /// Rejects unknown or unsupported reachable types and records half-precision evidence.
  void type(std::int64_t value, const std::string& name) {
    require_supported_floating_type(value, name);
    if (value == Tensor::UNDEFINED)
      throw std::invalid_argument("unknown reachable ONNX tensor type: " + name);
    half |= value == Tensor::FLOAT16;
  }

  /// Walks backward from scope outputs, returning referenced values owned by enclosing graphs.
  Names inspect_scope(const Graph& graph) {
    if (graph.sparse_initializer_size())
      throw std::invalid_argument(
          "sparse ONNX initializers cannot certify RF-DETR deployment precision");
    Index index(graph);
    Names visited, captures;
    std::vector<std::string> pending;
    for (const auto& output : graph.output())
      pending.push_back(output.name());
    while (!pending.empty()) {
      auto name = std::move(pending.back());
      pending.pop_back();
      if (name.empty() || !visited.insert(name).second)
        continue;
      const auto* value = index.declaration(name);
      const auto* tensor = index.constant(name);
      const auto* node = index.producer(name);
      if (value) {
        if (!value->type().has_tensor_type())
          throw std::invalid_argument("unresolved reachable ONNX tensor type: " + name);
        type(value->type().tensor_type().elem_type(), name);
      }
      if (tensor)
        type(tensor->data_type(), name);
      if (!node) {
        if (!tensor)
          captures.insert(name);
        continue;
      }
      if (!value && !tensor)
        throw std::invalid_argument("cannot infer the precision of reachable ONNX value: " + name);
      const auto& op = node->op_type();
      if (!standard_domain(node->domain()) ||
          !mmltk_onnx::OpSchemaRegistry::Instance()->GetSchema(op, opset, ""))
        throw std::invalid_argument("deployment precision of unknown operation is unverified: " +
                                    node->name());
      if (op == "Cast")
        type(integer(*node, "to", 0), name);
      if (op == "Constant") {
        for (const auto& a : node->attribute())
          if (a.has_t())
            type(a.t().data_type(), name);
      }
      if (one_of(op, {"QLinearConv", "QLinearMatMul", "MatMulInteger", "ConvInteger",
                      "DynamicQuantizeLinear"}))
        throw std::invalid_argument("unsupported quantized deployment operation: " + name);
      if (one_of(op, {"QuantizeLinear", "DequantizeLinear"})) {
        quantized = true;
        const auto* point = node->input_size() > 2 ? index.constant(node->input(2)) : nullptr;
        if (!point || point->data_type() != Tensor::INT8 ||
            (op == "QuantizeLinear" &&
             integer(*node, "output_dtype", Tensor::INT8) != Tensor::INT8))
          throw std::invalid_argument("RF-DETR Q/DQ requires signed INT8: " + name);
        if (op == "DequantizeLinear") {
          if (const auto* values = index.constant(node->input(0));
              values && values->data_type() != Tensor::INT8)
            throw std::invalid_argument(
                "RF-DETR dequantization input disagrees with its signed zero point: " + name);
        }
      }
      if (one_of(op, {"Conv", "MatMul", "Gemm"}) && node->input_size() >= 2) {
        const auto* activation = index.producer(node->input(0));
        const auto* weights = index.producer(node->input(1));
        if (activation && weights && activation->op_type() == "DequantizeLinear" &&
            weights->op_type() == "DequantizeLinear" && activation->input_size() >= 2 &&
            weights->input_size() >= 2) {
          const auto* q = index.producer(activation->input(0));
          const auto* values = index.constant(weights->input(0));
          weighted_int8 |= q && q->op_type() == "QuantizeLinear" && values &&
                           values->data_type() == Tensor::INT8;
        }
      }
      visit_child_graphs(node->attribute(), [&](const Graph& child) {
        for (const auto& capture : inspect_scope(child))
          pending.push_back(capture);
      });
      for (const auto& input : node->input())
        pending.push_back(input);
    }
    for (const auto& input : graph.input())
      captures.erase(input.name());
    return captures;
  }

  /// Infers types on a copy and rejects local functions or unresolved reachable inputs before
  /// certifying precision.
  explicit NumericalGraph(const Model& model) {
    if (model.functions_size())
      throw std::invalid_argument(
          "local ONNX functions cannot certify RF-DETR deployment precision");
    // Keep declarations and graph serialization supplied by the caller intact.
    // The registry propagates element types from operator schemas and attributes,
    // including intermediate values that have no user-authored value_info.
    for (const auto& domain : model.opset_import())
      if (standard_domain(domain.domain()))
        opset = common::math::checked_cast<int>(domain.version(), "invalid ONNX deployment opset");
    Model inferred(model);
    mmltk_onnx::shape_inference::InferShapes(inferred, mmltk_onnx::OpSchemaRegistry::Instance(),
                                             mmltk_onnx::ShapeInferenceOptions(true, 1));
    if (!inspect_scope(inferred.graph()).empty())
      throw std::invalid_argument("unresolved reachable ONNX inputs cannot certify precision");
  }
};
}  // namespace

std::optional<DeploymentArtifactFact> deployment_fact(const Model& model) {
  std::optional<DeploymentArtifactFact> result;
  for (const auto& item : model.metadata_props()) {
    if (item.key() != kDeploymentMetadata)
      continue;
    if (result)
      throw std::invalid_argument("duplicate ONNX deployment provenance");
    result = decode_deployment_fact(item.value());
  }
  return result;
}

void verify_graph_precision(const Model& model, const std::optional<DeploymentArtifactFact>& fact,
                            bool dynamic) {
  if (!fact && !dynamic)
    return;
  const NumericalGraph evidence(model);
  if (fact) {
    const bool mixed = fact->precision == DeploymentPrecision::MixedInt8Float16;
    if (mixed != evidence.quantized || (mixed && !evidence.weighted_int8) ||
        evidence.half != (fact->precision != DeploymentPrecision::Float32))
      throw std::invalid_argument("deployment precision disagrees with reachable ONNX computation");
  }
  if (dynamic) {
    const auto type = image_input(model.graph()).type().tensor_type().elem_type();
    if ((type != Tensor::FLOAT && type != Tensor::FLOAT16) || evidence.quantized)
      throw std::invalid_argument("dynamic RF-DETR profiles require floating ONNX");
  }
}

void clear_deployment_fact(Model& model) {
  auto* metadata = model.mutable_metadata_props();
  for (int i = metadata->size(); i-- > 0;)
    if (metadata->Get(i).key() == kDeploymentMetadata)
      metadata->DeleteSubrange(i, 1);
}

void set_deployment_fact(Model& model, const DeploymentArtifactFact& fact) {
  for (auto& item : *model.mutable_metadata_props()) {
    if (item.key() == kDeploymentMetadata) {
      item.set_value(encode_deployment_fact(fact));
      return;
    }
  }
  append_onnx_metadata(model, kDeploymentMetadata, [&] { return encode_deployment_fact(fact); });
}

void check_graph_input(const Model& source, const AdmittedDeploymentInput& admitted, bool mixed) {
  const auto& graph = source.graph();
  if (!graph.input_size())
    throw std::invalid_argument("ONNX deployment graph has no image input");
  const auto& image = mixed ? graph.input(0) : image_input(graph);
  const auto& dims = image.type().tensor_type().shape().dim();
  if (dims.size() != 4 || image.type().tensor_type().elem_type() != Tensor::FLOAT)
    throw std::invalid_argument("expected an FP32 NCHW image input");
  const std::int64_t expected[] = {admitted.graph_batch, admitted.channels, admitted.height,
                                   admitted.width};
  for (int i = 0; i < 4; ++i)
    if ((dims[i].has_dim_value() ? dims[i].dim_value() : -1) != expected[i])
      throw std::invalid_argument("graph image dimensions disagree with admitted input");
  visit_graphs(graph, [&](const Graph& g) {
    Names inputs;
    for (const auto& input : g.input())
      inputs.insert(input.name());
    for (const auto* list : {&g.input(), &g.output(), &g.value_info()})
      for (const auto& v : *list) {
        require_supported_floating_type(v.type().tensor_type().elem_type(), v.name());
        if (v.type().tensor_type().elem_type() == Tensor::FLOAT16)
          throw std::invalid_argument("source already contains FP16 declarations: " + v.name());
      }
    for (const auto& t : g.initializer()) {
      require_supported_floating_type(t.data_type(), t.name());
      if (t.data_type() == Tensor::FLOAT16)
        throw std::invalid_argument("source already contains FP16 initializer: " + t.name());
      if (mixed && inputs.contains(t.name()))
        throw std::invalid_argument("overridable graph input initializer: " + t.name());
    }
    for (const auto& n : g.node()) {
      if (one_of(n.op_type(), {"QuantizeLinear", "DequantizeLinear", "DynamicQuantizeLinear"}))
        throw std::invalid_argument("already explicitly quantized graph: " + n.name());
      if (n.op_type() == "Cast")
        require_supported_floating_type(integer(n, "to", 0), n.name());
      if (n.op_type() == "Cast" && integer(n, "to", 0) == Tensor::FLOAT16)
        throw std::invalid_argument("source already contains FP16 Cast: " + n.name());
      for (const auto& a : n.attribute()) {
        bool half = false;
        visit_dense_tensors(a, [&](const Tensor& t) {
          require_supported_floating_type(t.data_type(), n.name());
          half |= t.data_type() == Tensor::FLOAT16;
        });
        if (half)
          throw std::invalid_argument("source contains an FP16 tensor attribute: " + n.name());
      }
    }
  });
  if (!mixed)
    return;
  for (const auto& input : graph.input()) {
    const auto& shape = input.type().tensor_type().shape();
    if (shape.dim_size() && !shape.dim(0).has_dim_value())
      throw std::invalid_argument("INT8 requires static batch on graph input " + input.name());
  }
  check_output_order(graph, admitted.task, native_trace(source));
}

void lift_qdq_opset(Model& model) {
  std::optional<int> version;
  for (const auto& entry : model.opset_import()) {
    if (standard_domain(entry.domain()))
      version = std::max(version.value_or(0), static_cast<int>(entry.version()));
  }
  const int current = version.value_or(19);
  if (current >= 19)
    return;
  auto taken = tensor_names(model.graph());
  visit_graphs(*model.mutable_graph(), [&](Graph& g) {
    for (auto& n : *g.mutable_node()) {
      if (!standard_domain(n.domain()))
        continue;
      const auto& op = n.op_type();
      if (one_of(op, {"ReduceL1", "ReduceL2", "ReduceLogSum", "ReduceLogSumExp", "ReduceMax",
                      "ReduceMean", "ReduceMin", "ReduceProd", "ReduceSumSquare"})) {
        for (int i = 0; i < n.attribute_size(); ++i)
          if (n.attribute(i).name() == "axes") {
            auto name = unique_name((n.name().empty() ? op : n.name()) + "_axes", taken);
            const auto& axes = n.attribute(i).ints();
            append_integers(g, name, {axes.data(), static_cast<std::size_t>(axes.size())});
            n.mutable_attribute()->DeleteSubrange(i, 1);
            n.add_input(name);
            break;
          }
      } else if (op == "Split") {
        if ((n.input_size() < 2 || n.input(1).empty()) && !attribute(n, "num_outputs")) {
          integer_attribute(n, "num_outputs", n.output_size());
        }
      } else if (!one_of(op, {"Cast", "CastLike", "Constant", "Equal", "Identity", "If", "Loop",
                              "Reshape", "Scan", "Shape", "Size"}) &&
                 !(op == "Resize" && current >= 13) && !(op == "ScatterND" && current >= 16)) {
        if (!same_standard_schema(op, current, 19))
          throw std::invalid_argument("cannot preserve ONNX schema when lifting " + n.name() +
                                      " (" + op + ")");
      }
    }
  });
  for (auto& entry : *model.mutable_opset_import())
    if (standard_domain(entry.domain()))
      entry.set_version(19);
}

void prepare_calibration_graph(Model& model, const AdmittedDeploymentInput& admitted) {
  check_graph_input(model, admitted, true);
  normalize_native_weights(model);
  lift_qdq_opset(model);
  rewrite_patches(model, kInt8ChannelAlignment);
  infer_shapes(model);
}

void prepare_deployment_graph(Model& model, const AdmittedDeploymentInput& admitted,
                              DeploymentPrecision precision) {
  if (precision == DeploymentPrecision::Float32)
    return;
  bool mixed = precision == DeploymentPrecision::MixedInt8Float16;
  check_graph_input(model, admitted, mixed);
  clear_deployment_fact(model);
  convert_fp16(model);
  if (mixed) {
    lift_qdq_opset(model);
    normalize_native_weights(model);
    rewrite_patches(model, kInt8ChannelAlignment);
    rewrite_patches(model, 1);
  } else {
    preserve_attention_accumulation(model);
  }
}
}  // namespace mmltk::backend::models::rfdetr::precision
