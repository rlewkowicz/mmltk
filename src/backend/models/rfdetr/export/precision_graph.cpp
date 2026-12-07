#define ONNX_NAMESPACE mmltk_onnx
#include "precision_graph.h"
#include "src/backend/models/rfdetr/contract/output_roles.h"
#include <onnx/shape_inference/implementation.h>
#include <algorithm>
#include <bit>
#include <charconv>
#include <cstring>
#include <limits>
#include <stdexcept>

namespace mmltk::backend::models::rfdetr::precision {
namespace {
template<class Map> auto pointer_at(const Map& values, const std::string& key) -> Map::mapped_type {
 const auto found = values.find(key);
 return found == values.end() ? nullptr : found->second;
}
bool standard_domain(std::string_view domain) { return domain.empty() || domain == "ai.onnx"; }
}
Index::Index(const Graph& graph) {
 for (const auto& t : graph.initializer()) constants.emplace(t.name(), &t);
 for (const auto* values : {&graph.input(), &graph.output(), &graph.value_info()})
  for (const auto& value : *values) declarations.try_emplace(value.name(), &value);
 for (const auto& value : graph.output()) outputs.insert(value.name());
 for (const auto& node : graph.node()) {
  ++occurrences[node.name()];
  for (int i = 0; i < node.input_size(); ++i) if (!node.input(i).empty()) consumers[node.input(i)].push_back({&node, i});
  for (const auto& name : node.output()) {
   if (!name.empty() && !producers.emplace(name, &node).second) throw std::invalid_argument("duplicate ONNX value definition: " + name);
  }
  if (node.output_size() != 1 || !standard_domain(node.domain())) continue;
  if (node.op_type() == "Constant") {
   const auto* value = attribute(node, "value");
   if (value && value->has_t()) constants.emplace(node.output(0), &value->t());
  } else if (node.op_type() == "Identity" && node.input_size() == 1) {
   if (const auto* source = constant(node.input(0))) constants.emplace(node.output(0), source);
  }
 }
}
const Node* Index::producer(const std::string& key) const { return pointer_at(producers, key); }
const Tensor* Index::constant(const std::string& key) const { return pointer_at(constants, key); }
std::span<const Operand> Index::readers(const std::string& key) const {
 const auto found = consumers.find(key);
 return found == consumers.end() ? std::span<const Operand>{} : std::span<const Operand>(found->second);
}
std::vector<std::int64_t> Index::shape(const std::string& key) const {
 std::vector<std::int64_t> dims;
 if (const auto* value = pointer_at(declarations, key))
  for (const auto& dim : value->type().tensor_type().shape().dim()) dims.push_back(dim.has_dim_value() ? dim.dim_value() : -1);
 return dims;
}
const Value& image_input(const Graph& graph) {
 if (!graph.input_size()) throw std::invalid_argument("ONNX model has no graph inputs");
 Names initializers;
 for (const auto& tensor : graph.initializer()) initializers.insert(tensor.name());
 for (const auto& input : graph.input()) if (!initializers.contains(input.name())) return input;
 return graph.input(0);
}
const Attribute* attribute(const Node& node, std::string_view name) {
 for (const auto& item : node.attribute()) if (item.name() == name) return &item;
 return nullptr;
}
std::int64_t integer(const Node& node, std::string_view name, std::int64_t fallback) {
 const auto* item = attribute(node, name);
 return item ? item->i() : fallback;
}
bool one_of(std::string_view value, std::initializer_list<std::string_view> options) { return std::ranges::find(options, value) != options.end(); }
Names tensor_names(const Graph& graph) {
 Names taken;
 visit_graphs(graph, [&](const Graph& g) {
  for (const auto* list : {&g.input(), &g.output(), &g.value_info()}) for (const auto& v : *list) taken.insert(v.name());
  for (const auto& t : g.initializer()) taken.insert(t.name());
  for (const auto& n : g.node()) {
   taken.insert(n.input().begin(), n.input().end());
   taken.insert(n.output().begin(), n.output().end());
  }
 });
 return taken;
}
std::string unique_name(std::string base, Names& taken) {
 if (taken.insert(base).second) return base;
 for (unsigned i = 1;; ++i) {
  auto next = base + "_" + std::to_string(i);
  if (taken.insert(next).second) return next;
 }
}
Tensor& append_integers(Graph& graph, std::string name, std::span<const std::int64_t> data) {
 auto* t = graph.add_initializer();
 t->set_name(std::move(name));
 t->set_data_type(Tensor::INT64);
 t->add_dims(static_cast<std::int64_t>(data.size()));
 for (auto n : data) t->add_int64_data(n);
 return *t;
}
std::size_t element_count(const Tensor& tensor) {
 std::size_t size = 1;
 for (auto extent : tensor.dims()) {
  if (extent < 0 || (extent && size > std::numeric_limits<std::size_t>::max() / static_cast<std::size_t>(extent))) throw std::invalid_argument("invalid ONNX tensor dimensions: " + tensor.name());
  size *= static_cast<std::size_t>(extent);
 }
 return size;
}
std::vector<std::int64_t> integers(const Tensor& tensor) {
 if (tensor.data_type() != Tensor::INT64) throw std::invalid_argument("expected INT64 ONNX shape/index tensor");
 const auto count = element_count(tensor);
 if (tensor.has_raw_data() && count <= SIZE_MAX / sizeof(std::int64_t) && tensor.raw_data().size() == count * sizeof(std::int64_t)) {
  std::vector<std::int64_t> data(count);
  if (count) std::memcpy(data.data(), tensor.raw_data().data(), tensor.raw_data().size());
  return data;
 }
 if (!tensor.has_raw_data() && std::size_t(tensor.int64_data_size()) == count) return {tensor.int64_data().begin(), tensor.int64_data().end()};
 throw std::invalid_argument("invalid ONNX INT64 payload: " + tensor.name());
}
std::string floating_bytes(const Tensor& t) {
 static_assert(std::endian::native == std::endian::little);
 if (t.data_type() != Tensor::FLOAT && t.data_type() != Tensor::FLOAT16) throw std::invalid_argument("expected FLOAT or FLOAT16 ONNX tensor: " + t.name());
 const auto count = element_count(t);
 const auto width = t.data_type() == Tensor::FLOAT ? sizeof(float) : sizeof(std::uint16_t);
 if (count > SIZE_MAX / width) throw std::invalid_argument("oversized ONNX tensor: " + t.name());
 if (t.has_raw_data() && t.raw_data().size() == count * width) return t.raw_data();
 if (!t.has_raw_data() && t.data_type() == Tensor::FLOAT && count == std::size_t(t.float_data_size())) {
  if (!count) return {};
  return std::string(reinterpret_cast<const char*>(t.float_data().data()), count * width);
 }
 if (!t.has_raw_data() && t.data_type() == Tensor::FLOAT16 && count == std::size_t(t.int32_data_size())) {
  std::string bytes(count * width, '\0');
  for (std::size_t i = 0; i < count; ++i) {
   auto bits = static_cast<std::uint16_t>(t.int32_data(static_cast<int>(i)));
   std::memcpy(bytes.data() + i * width, &bits, width);
  }
  return bytes;
 }
 throw std::invalid_argument("invalid or unresolved external ONNX floating payload: " + t.name());
}
void infer_shapes(Model& model) { mmltk_onnx::shape_inference::InferShapes(model, mmltk_onnx::OpSchemaRegistry::Instance()); }
std::optional<Origin> native_origin(const Node& node) {
 std::string_view name = node.name();
 if (!name.starts_with("/native/") || !standard_domain(node.domain())) return {};
 name.remove_prefix(8);
 auto path = name.find('/'), kind = name.rfind('/');
 if (path == 0 || path == kind || kind == name.npos) return {};
 auto leaf = name.substr(kind + 1);
 if (!leaf.starts_with(node.op_type())) return {};
 leaf.remove_prefix(node.op_type().size());
 if (leaf.empty() || leaf.front() != '_') return {};
 leaf.remove_prefix(1);
 unsigned number = 0;
 const auto [end, error] = std::from_chars(leaf.data(), leaf.data() + leaf.size(), number);
 if (error != std::errc{} || end != leaf.data() + leaf.size()) return {};
 return Origin{name.substr(0, path), name.substr(path+1, kind-path-1)};
}
bool native_trace(const Model& model) {
 return std::ranges::any_of(model.metadata_props(), [](const auto& item) { return item.key() == native_format_key && item.value() == "1"; });
}
namespace {
void check_output_order(const Graph& graph,ModelTask task,bool native) {
 std::vector<std::string_view> roles;
 RfdetrOutputSchema::visit([&]<RfdetrOutputRole>(RfdetrOutputPolicy p) { if (p.supports(task)) roles.push_back(native ? p.name : p.upstream_name); });
 if (!native) std::swap(roles.at(RfdetrOutputSchema::index<RfdetrOutputRole::Boxes>()), roles.at(RfdetrOutputSchema::index<RfdetrOutputRole::Logits>()));
 if (std::size_t(graph.output_size()) != roles.size()) throw std::invalid_argument("unexpected INT8 deployment output count");
 for (int i=0;i<graph.output_size();++i) if (graph.output(i).name() != roles[i]) throw std::invalid_argument("unexpected INT8 deployment output order at " + graph.output(i).name());
}
}
void mark_native_trace(Model& model, ModelTask task) {
 check_output_order(model.graph(),task,true);
 auto* version = model.add_metadata_props();
 version->set_key(native_format_key);
 version->set_value("1");
}
void check_graph_input(const Model& source, const AdmittedDeploymentInput& admitted, bool mixed) {
 const auto& graph = source.graph();
 if (!graph.input_size()) throw std::invalid_argument("ONNX deployment graph has no image input");
 const auto& image = mixed ? graph.input(0) : image_input(graph);
 const auto& dims = image.type().tensor_type().shape().dim();
 if (dims.size() != 4 || image.type().tensor_type().elem_type() != Tensor::FLOAT) throw std::invalid_argument("expected an FP32 NCHW image input");
 const std::int64_t expected[] = {admitted.graph_batch, admitted.channels, admitted.height, admitted.width};
 for (int i=0;i<4;++i) if ((dims[i].has_dim_value() ? dims[i].dim_value() : -1) != expected[i]) throw std::invalid_argument("graph image dimensions disagree with admitted input");
 visit_graphs(graph, [&](const Graph& g) {
  Names inputs;
  for (const auto& input : g.input()) inputs.insert(input.name());
  for (const auto* list : {&g.input(), &g.output(), &g.value_info()}) for (const auto& v : *list)
   if (v.type().tensor_type().elem_type() == Tensor::FLOAT16) throw std::invalid_argument("source already contains FP16 declarations: " + v.name());
  for (const auto& t : g.initializer()) {
   if (t.data_type() == Tensor::FLOAT16) throw std::invalid_argument("source already contains FP16 initializer: " + t.name());
   if (mixed && inputs.contains(t.name())) throw std::invalid_argument("overridable graph input initializer: " + t.name());
  }
  for (const auto& n : g.node()) {
   if (one_of(n.op_type(), {"QuantizeLinear","DequantizeLinear","DynamicQuantizeLinear"})) throw std::invalid_argument("already explicitly quantized graph: " + n.name());
   if (n.op_type() == "Cast" && integer(n, "to", 0) == Tensor::FLOAT16) throw std::invalid_argument("source already contains FP16 Cast: " + n.name());
   for (const auto& a : n.attribute()) {
    if (a.has_t() && a.t().data_type() == Tensor::FLOAT16) throw std::invalid_argument("source contains an FP16 tensor attribute: " + n.name());
    for (const auto& t : a.tensors()) if (t.data_type() == Tensor::FLOAT16) throw std::invalid_argument("source contains an FP16 tensor attribute: " + n.name());
   }
  }
 });
 if (!mixed) return;
 for (const auto& input : graph.input()) {
  const auto& shape = input.type().tensor_type().shape();
  if (shape.dim_size() && !shape.dim(0).has_dim_value()) throw std::invalid_argument("INT8 requires static batch on graph input " + input.name());
 }
 check_output_order(graph,admitted.task,native_trace(source));
}
void lift_qdq_opset(Model& model) {
 std::optional<int> version;
 for (const auto& entry : model.opset_import()) {
  if (standard_domain(entry.domain())) version = std::max(version.value_or(0), static_cast<int>(entry.version()));
 }
 const int current = version.value_or(19);
 if (current >= 19) return;
 auto taken = tensor_names(model.graph());
 visit_graphs(*model.mutable_graph(), [&](Graph& g) {
  for (auto& n : *g.mutable_node()) {
   if (!standard_domain(n.domain())) continue;
   const auto& op = n.op_type();
   if (one_of(op, {"ReduceL1","ReduceL2","ReduceLogSum","ReduceLogSumExp","ReduceMax","ReduceMean","ReduceMin","ReduceProd","ReduceSumSquare"})) {
    for (int i=0;i<n.attribute_size();++i) if (n.attribute(i).name() == "axes") {
     auto name = unique_name((n.name().empty() ? op : n.name()) + "_axes", taken);
     const auto& axes = n.attribute(i).ints();
     append_integers(g, name, {axes.data(), static_cast<std::size_t>(axes.size())});
     n.mutable_attribute()->DeleteSubrange(i,1);
     n.add_input(name);
     break;
    }
   } else if (op == "Split") {
    if ((n.input_size() < 2 || n.input(1).empty()) && !attribute(n,"num_outputs")) {
     auto* count = n.add_attribute(); count->set_name("num_outputs"); count->set_type(Attribute::INT); count->set_i(n.output_size());
    }
   } else if (!one_of(op, {"Cast","CastLike","Constant","Equal","Identity","If","Loop","Reshape","Scan","Shape","Size"}) && !(op == "Resize" && current >= 13) && !(op == "ScatterND" && current >= 16)) {
    auto* registry = mmltk_onnx::OpSchemaRegistry::Instance();
    const auto* old = registry->GetSchema(op,current,""); const auto* lifted = registry->GetSchema(op,19,"");
    if (!old || !lifted || old->SinceVersion() != lifted->SinceVersion()) throw std::invalid_argument("cannot preserve ONNX schema when lifting " + n.name() + " (" + op + ")");
   }
  }
 });
 for (auto& entry : *model.mutable_opset_import()) if (standard_domain(entry.domain())) entry.set_version(19);
}
void prepare_calibration_graph(Model& model, const AdmittedDeploymentInput& admitted) {
 check_graph_input(model, admitted, true);
 normalize_native_weights(model);
 lift_qdq_opset(model);
 rewrite_patches(model,32);
 infer_shapes(model);
}
void prepare_deployment_graph(Model& model, const AdmittedDeploymentInput& admitted, DeploymentPrecision precision) {
 if (precision == DeploymentPrecision::Float32) return;
 bool mixed = precision == DeploymentPrecision::MixedInt8Float16;
 check_graph_input(model, admitted, mixed);
 convert_fp16(model);
 if (mixed) {
  lift_qdq_opset(model);
  normalize_native_weights(model);
  rewrite_patches(model,32);
  rewrite_patches(model,1);
 }
}
}  // namespace mmltk::backend::models::rfdetr::precision
