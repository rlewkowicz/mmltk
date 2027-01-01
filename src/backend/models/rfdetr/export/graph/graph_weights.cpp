// RF-DETR TensorRT deployment algorithm. Copyright (c) 2025 Roboflow. Apache-2.0, see NOTICE.
#include "precision/precision_graph.h"
#include "onnx_graph.h"
#include "onnx_metadata.h"
#include <google/protobuf/repeated_ptr_field.h>
#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace mmltk::backend::models::rfdetr::precision {
namespace {
/// Returns the single INT64 constant behind a value name, or empty for a different type or extent.
std::optional<std::int64_t> scalar_integer(const Index& index, const std::string& value) {
  const auto* tensor = index.constant(value);
  if (!tensor || tensor->data_type() != Tensor::INT64 || element_count(*tensor) != 1)
    return {};
  return integers(*tensor).front();
}

/// Follows unary Identity producers to the original producing operation.
const Node* unalias(const Index& index, std::string value) {
  auto* node = index.producer(value);
  while (node && node->op_type() == "Identity" && node->input_size() == 1)
    node = index.producer(node->input(0));
  return node;
}

/// Borrows a contiguous row selection from a native linear weight matrix.
struct WeightView {
  /// Source constant kept alive by the indexed graph.
  const Tensor* tensor;
  /// Zero-based first row of the selected projection.
  std::int64_t first;
  /// Number of rows to transpose.
  std::int64_t rows;
  /// Source matrix width in elements.
  std::int64_t columns;
};

/// Recognizes a native weight transpose or a unit-stride row slice of a packed projection and
/// validates its origin.
std::optional<WeightView> linear_weight(const Index& index, const Node& transpose,
                                        std::string_view module) {
  if (transpose.input_size() != 1)
    return {};
  const auto* perm = attribute(transpose, "perm");
  if (perm && !std::ranges::equal(perm->ints(), std::array{1, 0}))
    return {};
  auto input = transpose.input(0);
  auto* source = unalias(index, input);
  const bool sliced = source && source->op_type() == "Slice";
  const auto* slice = sliced ? source : nullptr;
  if (sliced) {
    if (slice->input_size() != 5 || scalar_integer(index, slice->input(3)) != 0 ||
        scalar_integer(index, slice->input(4)) != 1)
      return {};
    input = slice->input(0);
    source = unalias(index, input);
  }
  const auto param = source ? native_origin(*source) : std::nullopt;
  const auto member = std::string(module) + (sliced ? ".in_proj_weight" : ".weight");
  auto* tensor = index.constant(input);
  if (!param || param->operation != "prim::GetAttr" || param->module != member || !tensor ||
      tensor->dims_size() != 2 ||
      (tensor->data_type() != Tensor::FLOAT && tensor->data_type() != Tensor::FLOAT16))
    return {};
  const auto rows = tensor->dims(0), columns = tensor->dims(1);
  if (rows <= 0 || columns <= 0)
    return {};
  if (!slice)
    return WeightView{tensor, 0, rows, columns};
  auto first = scalar_integer(index, slice->input(1)),
       stop = scalar_integer(index, slice->input(2));
  if (!first || !stop || *first < 0 || *stop > rows || *stop <= *first)
    return {};
  return WeightView{tensor, *first, *stop - *first, columns};
}

/// Copies selected rows in transposed order while preserving the original floating-point bit
/// patterns.
Tensor transposed(const WeightView& view) {
  Tensor t;
  t.set_data_type(view.tensor->data_type());
  t.add_dims(view.columns);
  t.add_dims(view.rows);
  const FloatingElements data(*view.tensor);
  const auto width = data.width();
  const auto rows = static_cast<std::size_t>(view.rows),
             columns = static_cast<std::size_t>(view.columns);
  std::string bytes(rows * columns * width, '\0');
  for (std::size_t r = 0; r < rows; ++r)
    for (std::size_t c = 0; c < columns; ++c)
      data.copy_element((static_cast<std::size_t>(view.first) + r) * columns + c,
                        bytes.data() + (c * rows + r) * width);
  t.set_raw_data(std::move(bytes));
  return t;
}

/// Metadata key linking normalized graph weights to their native module.
constexpr auto weight_origin_key = "mmltk.rfdetr.weight_module";

/// Records the originating module on a rewritten operation.
void bind_weight(Node& node, std::string_view module) {
  append_onnx_metadata(node, weight_origin_key, [module] { return std::string(module); });
}
}  // namespace

std::string_view weight_module(const Node& node) {
  for (const auto& e : node.metadata_props())
    if (e.key() == weight_origin_key)
      return e.value();
  return {};
}

void normalize_native_weights(Model& model) {
  if (!native_trace(model))
    return;
  auto& graph = *model.mutable_graph();
  const auto needs_axis = [](const Node& node) {
    const auto origin = native_origin(node);
    return origin && one_of(origin->operation, {"aten::layer_norm", "aten::native_layer_norm"}) &&
           node.op_type() == "LayerNormalization" && node.input_size() &&
           integer(node, "axis", -1) >= 0;
  };
  if (std::ranges::any_of(graph.node(), needs_axis)) {
    infer_shapes(model);
    const Index shapes(graph);
    for (auto& node : *graph.mutable_node()) {
      if (!needs_axis(node))
        continue;
      const auto dimensions = shapes.shape(node.input(0));
      if (dimensions.empty() ||
          integer(node, "axis", -1) != static_cast<std::int64_t>(dimensions.size()) - 1)
        continue;
      for (auto& a : *node.mutable_attribute())
        if (a.name() == "axis")
          a.set_i(-1);
    }
  }
  Index index(graph);
  auto names = tensor_names(graph);
  std::unordered_map<const Tensor*, std::map<std::pair<std::int64_t, std::int64_t>, std::string>>
      matrices;
  Names candidates;
  for (auto& node : *graph.mutable_node()) {
    // Imported metadata never establishes parameter ownership. Reconstruct it
    // from the registered GetAttr on the weight edge for this preparation.
    for (int i = node.metadata_props_size() - 1; i >= 0; --i)
      if (node.metadata_props(i).key() == weight_origin_key)
        node.mutable_metadata_props()->DeleteSubrange(i, 1);
    auto origin = native_origin(node);
    if (!origin || node.input_size() < 2)
      continue;
    if (node.op_type() == "Conv" &&
        one_of(origin->operation, {"aten::conv2d", "aten::_convolution"})) {
      const auto* kernel = unalias(index, node.input(1));
      auto param = kernel ? native_origin(*kernel) : std::nullopt;
      if (param && param->operation == "prim::GetAttr" &&
          param->module == std::string(origin->module) + ".weight" && index.constant(node.input(1)))
        bind_weight(node, origin->module);
      continue;
    }
    if (node.op_type() != "MatMul" ||
        !one_of(origin->operation, {"aten::linear", "mmltk::linear_relu"}))
      continue;
    const auto* transpose = unalias(index, node.input(1));
    const auto trans = transpose ? native_origin(*transpose) : std::nullopt;
    if (!trans || trans->module != origin->module || trans->operation != origin->operation ||
        transpose->op_type() != "Transpose")
      continue;
    auto weight = linear_weight(index, *transpose, origin->module);
    if (!weight)
      continue;
    auto [found, added] =
        matrices[weight->tensor].try_emplace(std::pair{weight->first, weight->rows});
    if (added) {
      found->second = unique_name(transpose->output(0) + "_matrix", names);
      auto* matrix = graph.add_initializer();
      *matrix = transposed(*weight);
      matrix->set_name(found->second);
    }
    candidates.insert(node.input(1));
    node.set_input(1, found->second);
    bind_weight(node, origin->module);
  }
  // Remove only the now-unused definitions feeding replaced matrices. Count nested
  // captures and graph outputs before unlinking shared parameter/view chains.
  std::unordered_map<std::string, int> uses;
  visit_graphs(graph, [&](const Graph& g) {
    for (const auto& n : g.node())
      for (const auto& input : n.input())
        ++uses[input];
    for (const auto& v : g.output())
      ++uses[v.name()];
  });
  Names removed;
  for (int i = graph.node_size() - 1; i >= 0; --i) {
    const auto& node = graph.node(i);
    if (node.output_size() != 1 || !candidates.contains(node.output(0)) || uses[node.output(0)] ||
        !one_of(node.op_type(), {"Transpose", "Slice", "Constant", "Identity"}))
      continue;
    removed.insert(node.output(0));
    for (const auto& input : node.input()) {
      --uses[input];
      candidates.insert(input);
    }
    graph.mutable_node()->DeleteSubrange(i, 1);
  }
  for (int i = graph.value_info_size() - 1; i >= 0; --i)
    if (removed.contains(graph.value_info(i).name()))
      graph.mutable_value_info()->DeleteSubrange(i, 1);
}

namespace {
/// Accepts an omitted list attribute or an exact match to the expected sequence.
bool equal_attribute(const Node& n, std::string_view name, std::span<const std::int64_t> expected) {
  const auto* a = attribute(n, name);
  return !a || std::ranges::equal(a->ints(), expected);
}

/// Appends an integer permutation to a transpose operation in the given axis order.
void permutation(Node& n, std::initializer_list<int> order) {
  auto* a = n.add_attribute();
  a->set_name("perm");
  a->set_type(Attribute::INTS);
  for (auto i : order)
    a->add_ints(i);
}
}  // namespace

void rewrite_patches(Model& model, int multiple) {
  if (multiple <= 0)
    throw std::invalid_argument("patch alignment must be positive");
  bool native = native_trace(model);
  auto& graph = *model.mutable_graph();
  std::vector<int> candidates;
  {
    Index index(graph);
    for (int i = 0; i < graph.node_size(); ++i) {
      const auto& n = graph.node(i);
      if (n.op_type() != "Conv" || n.input_size() < 2 || n.output_size() != 1 ||
          !index.unique_position(n.name()))
        continue;
      const bool encoder =
          encoder_region(native ? weight_module(n) : std::string_view(n.name()), native);
      const auto* t = index.constant(n.input(1));
      if (!encoder || !t || t->dims_size() != 4 || t->dims(1) <= 0 ||
          t->dims(1) % kInt8ChannelAlignment == 0 || integer(n, "group", 1) != 1)
        continue;
      if (std::ranges::any_of(graph.input(), [&](const auto& v) { return v.name() == n.input(1); }))
        continue;
      const auto patch = t->dims(2);
      if (patch <= 0 || t->dims(3) != patch || t->dims(0) <= 0 || !element_count(*t) ||
          (element_count(*t) / t->dims(0)) % multiple != 0)
        continue;
      const std::array<std::int64_t, 2> stride{patch, patch}, unit{1, 1};
      if ((!attribute(n, "strides") && patch != 1) || !equal_attribute(n, "strides", stride) ||
          !equal_attribute(n, "dilations", unit))
        continue;
      if (const auto* pads = attribute(n, "pads");
          pads && std::ranges::any_of(pads->ints(), [](auto v) { return v != 0; }))
        continue;
      if (const auto* pad = attribute(n, "auto_pad"); pad && pad->s() != "NOTSET")
        continue;
      candidates.push_back(i);
    }
  }
  if (candidates.empty())
    return;
  infer_shapes(model);
  Index index(graph);
  auto taken = tensor_names(graph);
  Names nodes, kernels;
  for (const auto& n : graph.node())
    nodes.insert(n.name());
  std::unordered_map<int, google::protobuf::RepeatedPtrField<Node>> rewrites;
  for (int i : candidates) {
    const auto& n = graph.node(i);
    auto& t = *index.constant(n.input(1));
    const auto image = index.shape(n.input(0));
    const auto p = t.dims(2);
    if (image.size() != 4 || std::ranges::any_of(image, [](auto d) { return d <= 0; }) ||
        image[1] != t.dims(1) || image[2] % p || image[3] % p)
      continue;
    std::string stem = n.name().substr(0, n.name().rfind('/'));
    auto matmul = stem + "/MatMul";
    if (!nodes.insert(matmul).second)
      continue;
    auto tensor = [&](std::string key) {
      return unique_name(stem + "/" + key, taken);
    };
    auto cut_shape = tensor("cut_shape"), cut = tensor("cut"), ordered = tensor("ordered"),
         row_shape = tensor("rows_shape"), rows = tensor("rows"), matrix = tensor("matrix"),
         product = tensor("product"), biased = tensor("biased"),
         image_shape = tensor("image_shape"), patches = tensor("image");
    const auto h = image[2] / p, w = image[3] / p, channels = t.dims(0),
               cols = static_cast<std::int64_t>(element_count(t) / channels);
    if (h > std::numeric_limits<std::int64_t>::max() / w)
      throw std::invalid_argument("patch grid overflows ONNX dimension");
    append_integers(graph, cut_shape, std::array{image[0], image[1], h, p, w, p});
    append_integers(graph, row_shape, std::array{image[0], h * w, cols});
    append_integers(graph, image_shape, std::array{image[0], h, w, channels});
    auto* m = graph.add_initializer();
    *m = transposed({&t, 0, channels, cols});
    m->set_name(matrix);
    auto& ops = rewrites[i];
    auto emit = [&](std::string op, std::string label, std::initializer_list<std::string> inputs,
                    std::string output) -> Node& {
      return append_op(ops, std::move(op), unique_name(stem + "/" + label, nodes), inputs,
                       std::move(output));
    };
    emit("Reshape", "Cut", {n.input(0), cut_shape}, cut);
    permutation(emit("Transpose", "Order", {cut}, ordered), {0, 2, 4, 1, 3, 5});
    emit("Reshape", "Rows", {ordered, row_shape}, rows);
    auto& mm = append_op(ops, "MatMul", matmul, {rows, matrix}, product);
    if (native)
      bind_weight(mm, weight_module(n));
    if (n.input_size() > 2 && !n.input(2).empty()) {
      emit("Add", "Bias", {product, n.input(2)}, biased);
      product = biased;
    }
    emit("Reshape", "Image", {product, image_shape}, patches);
    permutation(emit("Transpose", "Channels", {patches}, n.output(0)), {0, 3, 1, 2});
    kernels.insert(n.input(1));
  }
  if (rewrites.empty())
    return;
  google::protobuf::RepeatedPtrField<Node> ordered;
  for (int i = 0; i < graph.node_size(); ++i) {
    if (auto found = rewrites.find(i); found != rewrites.end())
      for (auto& n : found->second)
        ordered.Add()->Swap(&n);
    else
      ordered.Add()->Swap(graph.mutable_node(i));
  }
  graph.mutable_node()->Swap(&ordered);
  drop_unread_initializers(graph, std::move(kernels));
}
}  // namespace mmltk::backend::models::rfdetr::precision
