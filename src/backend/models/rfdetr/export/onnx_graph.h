#pragma once
#include <onnx/onnx_pb.h>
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
struct Operand {
 const Node* node;
 int slot;
};
// Lookups describe one graph scope at construction. Reindex after editing its
// topology before resolving operations, readers or bindings in the new graph.
class Index final {
public:
 explicit Index(const Graph& graph);
 std::optional<int> unique_position(const std::string& operation) const;
 const Node& require_operation(const std::string& operation) const;
 const std::string& require_input(const std::string& operation, int slot) const;
 const Value* declaration(const std::string& value) const;
 const Node* producer(const std::string& value) const;
 const Tensor* constant(const std::string& value) const;
 std::span<const Operand> readers(const std::string& value) const;
 bool is_output(const std::string& value) const;
 std::vector<std::int64_t> shape(const std::string& value) const;
 template <class F>
 void visit_declarations(const F& visit) const {
  for (const auto& [name, value] : declarations_) visit(*value);
 }
 template <class F>
 void visit_constants(const F& visit) const {
  for (const auto& [name, tensor] : constants_) visit(name, *tensor);
 }

private:
 const Graph& graph_;
 std::unordered_map<std::string, int> positions_;
 std::unordered_map<std::string, const Node*> producers_;
 std::unordered_map<std::string, const Tensor*> constants_;
 std::unordered_map<std::string, std::vector<Operand>> consumers_;
 std::unordered_map<std::string, const Value*> declarations_;
 Names outputs_;
};
// Both node attributes and function default attributes can contain child graphs.
template <class Attributes, class F>
void visit_child_graphs(Attributes& attributes, const F& visit) {
 for (auto& attr : attributes) {
  if constexpr (std::is_const_v<Attributes>) {
   if (attr.has_g()) visit(attr.g());
   for (const auto& child : attr.graphs()) visit(child);
  } else {
   if (attr.has_g()) visit(*attr.mutable_g());
   for (auto& child : *attr.mutable_graphs()) visit(child);
  }
 }
}
template <class G, class F>
void visit_graphs(G& graph, const F& visit) {
 visit(graph);
 const auto descend = [&](G& child) { visit_graphs(child, visit); };
 if constexpr (std::is_const_v<G>) {
  for (const auto& node : graph.node()) visit_child_graphs(node.attribute(), descend);
 } else {
  for (auto& node : *graph.mutable_node()) visit_child_graphs(*node.mutable_attribute(), descend);
 }
}
bool standard_domain(std::string_view domain);
bool same_standard_schema(const std::string& operation, int from, int to);
void drop_unread_initializers(Graph& graph, Names candidates);
const Attribute* attribute(const Node& node, std::string_view name);
std::int64_t integer(const Node& node, std::string_view name, std::int64_t fallback);
bool one_of(std::string_view value, std::initializer_list<std::string_view> options);
Names tensor_names(const Graph& graph);
std::string unique_name(std::string base, Names& taken);
Tensor& append_integers(Graph& graph, std::string name, std::span<const std::int64_t> data);
Node& append_op(google::protobuf::RepeatedPtrField<Node>& nodes, std::string op, std::string name, std::initializer_list<std::string> inputs, std::string output);
std::vector<std::int64_t> integers(const Tensor& data);
std::size_t element_count(const Tensor& tensor);
// Borrows validated protobuf storage, including typed half-in-int32 payloads.
class FloatingElements final {
public:
 explicit FloatingElements(const Tensor& tensor);
 [[nodiscard]] std::size_t size() const { return count_; }
 [[nodiscard]] std::size_t width() const { return width_; }
 [[nodiscard]] float operator[](std::size_t index) const;
 void copy_element(std::size_t index, char* destination) const;

private:
 const Tensor& tensor_;
 std::size_t count_, width_;
};
std::string floating_bytes(const Tensor& tensor);
void infer_shapes(Model& model);
}  // namespace mmltk::backend::models::rfdetr::precision
