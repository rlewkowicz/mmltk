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
/// ONNX graph body containing operations, initializers and interface declarations.
using Graph = mmltk_onnx::GraphProto;
/// Complete serialized model structure including graph and opset imports.
using Model = mmltk_onnx::ModelProto;
/// Graph operation with named inputs, outputs and attributes.
using Node = mmltk_onnx::NodeProto;
/// Typed ONNX constant or initializer payload.
using Tensor = mmltk_onnx::TensorProto;
/// Named tensor declaration carrying type and shape information.
using Value = mmltk_onnx::ValueInfoProto;
/// Operation parameter that may contain tensors or nested graphs.
using Attribute = mmltk_onnx::AttributeProto;
/// Set of identifiers used for collision detection and graph membership checks.
using Names = std::unordered_set<std::string>;

/// Identifies a particular consumption of a graph value.
struct Operand {
  /// Borrowed operation reading the indexed value.
  const Node* node;
  /// Zero-based input position within the consuming operation.
  int slot;
};

/// Indexes a borrowed graph for structural inspection until edits invalidate its names or pointers.
class Index final {
public:
  /// Collects declarations, uses and constants while rejecting duplicate nonempty output
  /// definitions.
  explicit Index(const Graph& graph);
  /// Returns a node position only when its name occurs exactly once.
  std::optional<int> unique_position(const std::string& operation) const;
  /// Returns the uniquely named operation or distinguishes ambiguous and missing names by
  /// exception.
  const Node& require_operation(const std::string& operation) const;
  /// Resolves a required input on a unique node and rejects an absent slot.
  const std::string& require_input(const std::string& operation, int slot) const;
  /// Borrows an interface or intermediate declaration, returning null if unknown.
  const Value* declaration(const std::string& value) const;
  /// Finds the node defining a value, or null for values without a producing operation.
  const Node* producer(const std::string& value) const;
  /// Resolves an initializer, tensor Constant or recognized Identity alias, returning null if
  /// unresolved.
  const Tensor* constant(const std::string& value) const;
  /// Borrows every consuming input position, returning an empty span for unread values.
  std::span<const Operand> readers(const std::string& value) const;
  /// Checks whether a name is exposed through the graph output interface.
  bool is_output(const std::string& value) const;
  /// Returns declared extents with minus one for unknown dimensions and an empty vector without
  /// shape information.
  std::vector<std::int64_t> shape(const std::string& value) const;

  /// Visits the declarations retained by the lookup index.
  template <class F>
  void visit_declarations(const F& visit) const {
    for (const auto& [name, value] : declarations_)
      visit(*value);
  }

  /// Visits resolved constants through their indexed names.
  template <class F>
  void visit_constants(const F& visit) const {
    for (const auto& [name, tensor] : constants_)
      visit(name, *tensor);
  }

private:
  /// Source graph whose storage must outlive all borrowed lookup results.
  const Graph& graph_;
  /// Node positions by name with negative entries marking duplicates.
  std::unordered_map<std::string, int> positions_;
  /// Definition lookup for nonempty node outputs.
  std::unordered_map<std::string, const Node*> producers_;
  /// Named dense initializer and resolved constant pointers.
  std::unordered_map<std::string, const Tensor*> constants_;
  /// Input positions grouped by the value each consumes.
  std::unordered_map<std::string, std::vector<Operand>> consumers_;
  /// Value metadata indexed across inputs, outputs and intermediate declarations.
  std::unordered_map<std::string, const Value*> declarations_;
  /// Names visible to callers of the graph.
  Names outputs_;
};

/// Visits individual and repeated dense tensors in an attribute while preserving const access.
template <class A, class F>
void visit_dense_tensors(A& attribute, const F& visit) {
  if constexpr (std::is_const_v<A>) {
    if (attribute.has_t())
      visit(attribute.t());
    for (const auto& tensor : attribute.tensors())
      visit(tensor);
  } else {
    if (attribute.has_t())
      visit(*attribute.mutable_t());
    for (auto& tensor : *attribute.mutable_tensors())
      visit(tensor);
  }
}

/// Visits single and repeated graphs in node attributes or function defaults.
template <class Attributes, class F>
void visit_child_graphs(Attributes& attributes, const F& visit) {
  for (auto& attr : attributes) {
    if constexpr (std::is_const_v<Attributes>) {
      if (attr.has_g())
        visit(attr.g());
      for (const auto& child : attr.graphs())
        visit(child);
    } else {
      if (attr.has_g())
        visit(*attr.mutable_g());
      for (auto& child : *attr.mutable_graphs())
        visit(child);
    }
  }
}

/// Visits a graph before recursively descending into its node attribute graphs.
template <class G, class F>
void visit_graphs(G& graph, const F& visit) {
  visit(graph);
  const auto descend = [&](G& child) {
    visit_graphs(child, visit);
  };
  if constexpr (std::is_const_v<G>) {
    for (const auto& node : graph.node())
      visit_child_graphs(node.attribute(), descend);
  } else {
    for (auto& node : *graph.mutable_node())
      visit_child_graphs(*node.mutable_attribute(), descend);
  }
}

/// Recognizes the empty domain and the explicit standard ONNX domain.
bool standard_domain(std::string_view domain);
/// Checks that both opsets resolve the operator to the same registered schema revision.
bool same_standard_schema(const std::string& operation, int from, int to);
/// Removes candidate initializers unused by operations or interfaces throughout nested graph
/// scopes.
void drop_unread_initializers(Graph& graph, Names candidates);
/// Finds the first matching operation attribute or returns null.
const Attribute* attribute(const Node& node, std::string_view name);
/// Returns an integer attribute or the supplied default when absent.
std::int64_t integer(const Node& node, std::string_view name, std::int64_t fallback);
/// Checks exact membership in a short set of candidate spellings.
bool one_of(std::string_view value, std::initializer_list<std::string_view> options);
/// Collects declared and referenced tensor names across nested graphs.
Names tensor_names(const Graph& graph);
/// Reserves a free identifier by adding a numeric suffix on collision.
std::string unique_name(std::string base, Names& taken);
/// Appends an INT64 initializer containing the supplied sequence.
Tensor& append_integers(Graph& graph, std::string name, std::span<const std::int64_t> data);
/// Fills an operation's type, name, input list and output. Populate a fresh node so no existing
/// protobuf payload needs copying.
Node& populate_op(Node& node, std::string op, std::string name,
                  std::initializer_list<std::string> inputs, std::string output);
/// Attaches a named scalar integer to an operation.
void integer_attribute(Node& node, const char* name, std::int64_t value);
/// Appends and populates a single-output operation in the supplied node sequence.
Node& append_op(google::protobuf::RepeatedPtrField<Node>& nodes, std::string op, std::string name,
                std::initializer_list<std::string> inputs, std::string output);
/// Reads a validated INT64 tensor into contiguous signed values.
std::vector<std::int64_t> integers(const Tensor& data);
/// Computes the tensor's scalar count, rejecting negative or overflowing extents.
std::size_t element_count(const Tensor& tensor);

/// Provides checked access to resolved FLOAT or FLOAT16 tensor storage without converting the
/// entire payload.
class FloatingElements final {
public:
  /// Validates floating type, shape and raw or typed payload length before borrowing storage.
  explicit FloatingElements(const Tensor& tensor);

  /// Returns the validated number of scalar positions.
  [[nodiscard]] std::size_t size() const { return count_; }

  /// Returns bytes per stored scalar at the original precision.
  [[nodiscard]] std::size_t width() const { return width_; }

  /// Reads one element as a numeric value with bounds checking.
  [[nodiscard]] float operator[](std::size_t index) const;
  /// Copies one scalar's original bytes into caller storage large enough for its width.
  void copy_element(std::size_t index, char* destination) const;

private:
  /// Borrowed tensor owning the validated floating payload.
  const Tensor& tensor_;
  /// Element count established when constructing the view.
  std::size_t count_;
  /// Stored byte width used for scalar addressing.
  std::size_t width_;
};

/// Collects floating tensor storage as contiguous bytes without changing precision.
std::string floating_bytes(const Tensor& tensor);
/// Updates model shape information using the project ONNX schema registry.
void infer_shapes(Model& model);
}  // namespace mmltk::backend::models::rfdetr::precision
