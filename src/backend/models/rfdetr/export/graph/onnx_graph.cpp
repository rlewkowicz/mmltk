/// Selects the ONNX schema registry and protobuf types built for this project.
#define ONNX_NAMESPACE mmltk_onnx
#include "onnx_graph.h"
#include <onnx/defs/schema.h>
#include <onnx/shape_inference/implementation.h>
#include <algorithm>
#include <bit>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <stdfloat>
#include <utility>

namespace mmltk::backend::models::rfdetr::precision {
namespace {
/// Returns the indexed object pointer, or null when the lookup key is absent.
template <class Map>
auto pointer_at(const Map& values, const std::string& key) -> Map::mapped_type {
  const auto found = values.find(key);
  return found == values.end() ? nullptr : found->second;
}
}  // namespace

bool standard_domain(std::string_view domain) {
  return domain.empty() || domain == "ai.onnx";
}

bool same_standard_schema(const std::string& operation, int from, int to) {
  auto* registry = mmltk_onnx::OpSchemaRegistry::Instance();
  const auto* before = registry->GetSchema(operation, from, "");
  const auto* after = registry->GetSchema(operation, to, "");
  return before && after && before->SinceVersion() == after->SinceVersion();
}

Index::Index(const Graph& graph) : graph_(graph) {
  positions_.reserve(graph.node_size());
  for (const auto& t : graph.initializer())
    constants_.emplace(t.name(), &t);
  for (const auto* values : {&graph.input(), &graph.output(), &graph.value_info()})
    for (const auto& value : *values)
      declarations_.try_emplace(value.name(), &value);
  for (const auto& value : graph.output())
    outputs_.insert(value.name());
  for (int position = 0; position < graph.node_size(); ++position) {
    const auto& node = graph.node(position);
    if (!node.name().empty()) {
      auto [entry, inserted] = positions_.try_emplace(node.name(), position);
      if (!inserted)
        entry->second = -1;
    }
    for (int i = 0; i < node.input_size(); ++i)
      if (!node.input(i).empty())
        consumers_[node.input(i)].push_back({&node, i});
    for (const auto& name : node.output()) {
      if (!name.empty() && !producers_.emplace(name, &node).second)
        throw std::invalid_argument("duplicate ONNX value definition: " + name);
    }
    if (node.output_size() != 1 || !standard_domain(node.domain()))
      continue;
    if (node.op_type() == "Constant") {
      const auto* value = attribute(node, "value");
      if (value && value->has_t())
        constants_.emplace(node.output(0), &value->t());
    } else if (node.op_type() == "Identity" && node.input_size() == 1) {
      if (const auto* source = constant(node.input(0)))
        constants_.emplace(node.output(0), source);
    }
  }
}

std::optional<int> Index::unique_position(const std::string& operation) const {
  const auto found = positions_.find(operation);
  if (found == positions_.end() || found->second < 0)
    return std::nullopt;
  return found->second;
}

const Node& Index::require_operation(const std::string& operation) const {
  if (const auto position = unique_position(operation))
    return graph_.node(*position);
  if (positions_.contains(operation))
    throw std::invalid_argument("ambiguous ONNX operation: " + operation);
  throw std::invalid_argument("missing ONNX operation: " + operation);
}

const std::string& Index::require_input(const std::string& operation, int slot) const {
  const auto& node = require_operation(operation);
  if (slot < 0 || slot >= node.input_size() || node.input(slot).empty())
    throw std::invalid_argument("missing ONNX input slot " + std::to_string(slot) +
                                " on operation: " + operation);
  return node.input(slot);
}

const Value* Index::declaration(const std::string& key) const {
  return pointer_at(declarations_, key);
}

bool Index::is_output(const std::string& key) const {
  return outputs_.contains(key);
}

const Node* Index::producer(const std::string& key) const {
  return pointer_at(producers_, key);
}

const Tensor* Index::constant(const std::string& key) const {
  return pointer_at(constants_, key);
}

std::span<const Operand> Index::readers(const std::string& key) const {
  const auto found = consumers_.find(key);
  return found == consumers_.end() ? std::span<const Operand>{}
                                   : std::span<const Operand>(found->second);
}

std::vector<std::int64_t> Index::shape(const std::string& key) const {
  std::vector<std::int64_t> dims;
  if (const auto* value = declaration(key))
    for (const auto& dim : value->type().tensor_type().shape().dim())
      dims.push_back(dim.has_dim_value() ? dim.dim_value() : -1);
  return dims;
}

const Attribute* attribute(const Node& node, std::string_view name) {
  for (const auto& item : node.attribute())
    if (item.name() == name)
      return &item;
  return nullptr;
}

std::int64_t integer(const Node& node, std::string_view name, std::int64_t fallback) {
  const auto* item = attribute(node, name);
  return item ? item->i() : fallback;
}

bool one_of(std::string_view value, std::initializer_list<std::string_view> options) {
  return std::ranges::find(options, value) != options.end();
}

Names tensor_names(const Graph& graph) {
  Names taken;
  visit_graphs(graph, [&](const Graph& g) {
    for (const auto* list : {&g.input(), &g.output(), &g.value_info()})
      for (const auto& v : *list)
        taken.insert(v.name());
    for (const auto& t : g.initializer())
      taken.insert(t.name());
    for (const auto& n : g.node()) {
      taken.insert(n.input().begin(), n.input().end());
      taken.insert(n.output().begin(), n.output().end());
    }
  });
  return taken;
}

std::string unique_name(std::string base, Names& taken) {
  if (taken.insert(base).second)
    return base;
  for (unsigned i = 1;; ++i) {
    auto next = base + "_" + std::to_string(i);
    if (taken.insert(next).second)
      return next;
  }
}

Node& append_op(google::protobuf::RepeatedPtrField<Node>& nodes, std::string op, std::string name,
                std::initializer_list<std::string> inputs, std::string output) {
  return populate_op(*nodes.Add(), std::move(op), std::move(name), inputs, std::move(output));
}

void integer_attribute(Node& node, const char* name, std::int64_t value) {
  auto* attr = node.add_attribute();
  attr->set_type(Attribute::INT);
  attr->set_name(name);
  attr->set_i(value);
}

Node& populate_op(Node& node, std::string op, std::string name,
                  std::initializer_list<std::string> inputs, std::string output) {
  node.set_op_type(std::move(op));
  node.set_name(std::move(name));
  for (const auto& input : inputs)
    node.add_input(input);
  node.add_output(std::move(output));
  return node;
}

Tensor& append_integers(Graph& graph, std::string name, std::span<const std::int64_t> data) {
  auto* t = graph.add_initializer();
  t->set_name(std::move(name));
  t->set_data_type(Tensor::INT64);
  t->add_dims(static_cast<std::int64_t>(data.size()));
  for (auto n : data)
    t->add_int64_data(n);
  return *t;
}

std::size_t element_count(const Tensor& tensor) {
  std::size_t size = 1;
  for (auto extent : tensor.dims()) {
    if (extent < 0 || (extent && size > std::numeric_limits<std::size_t>::max() /
                                            static_cast<std::size_t>(extent)))
      throw std::invalid_argument("invalid ONNX tensor dimensions: " + tensor.name());
    size *= static_cast<std::size_t>(extent);
  }
  return size;
}

std::vector<std::int64_t> integers(const Tensor& tensor) {
  if (tensor.data_type() != Tensor::INT64)
    throw std::invalid_argument("expected INT64 ONNX shape/index tensor");
  const auto count = element_count(tensor);
  if (tensor.has_raw_data() && count <= SIZE_MAX / sizeof(std::int64_t) &&
      tensor.raw_data().size() == count * sizeof(std::int64_t)) {
    std::vector<std::int64_t> data(count);
    if (count)
      std::memcpy(data.data(), tensor.raw_data().data(), tensor.raw_data().size());
    return data;
  }
  if (!tensor.has_raw_data() && std::size_t(tensor.int64_data_size()) == count)
    return {tensor.int64_data().begin(), tensor.int64_data().end()};
  throw std::invalid_argument("invalid ONNX INT64 payload: " + tensor.name());
}

FloatingElements::FloatingElements(const Tensor& tensor)
    : tensor_(tensor),
      count_(element_count(tensor)),
      width_(tensor.data_type() == Tensor::FLOAT ? sizeof(float) : sizeof(std::float16_t)) {
  static_assert(std::endian::native == std::endian::little);
  if (tensor.data_type() != Tensor::FLOAT && tensor.data_type() != Tensor::FLOAT16)
    throw std::invalid_argument("expected FLOAT or FLOAT16 ONNX tensor: " + tensor.name());
  const auto stored =
      tensor.data_type() == Tensor::FLOAT ? tensor.float_data_size() : tensor.int32_data_size();
  if (count_ > SIZE_MAX / width_ ||
      (tensor.has_raw_data() ? tensor.raw_data().size() != count_ * width_
                             : count_ != static_cast<std::size_t>(stored)))
    throw std::invalid_argument("invalid or unresolved external ONNX floating payload: " +
                                tensor.name());
}

void FloatingElements::copy_element(std::size_t index, char* destination) const {
  if (index >= count_)
    throw std::out_of_range("ONNX floating element index");
  if (tensor_.has_raw_data())
    std::memcpy(destination, tensor_.raw_data().data() + index * width_, width_);
  else if (tensor_.data_type() == Tensor::FLOAT)
    std::memcpy(destination, tensor_.float_data().data() + index, width_);
  else {
    const auto bits = static_cast<std::uint16_t>(tensor_.int32_data(static_cast<int>(index)));
    std::memcpy(destination, &bits, width_);
  }
}

float FloatingElements::operator[](std::size_t index) const {
  if (width_ == sizeof(float)) {
    float value;
    copy_element(index, reinterpret_cast<char*>(&value));
    return value;
  }
  std::float16_t value;
  copy_element(index, reinterpret_cast<char*>(&value));
  return static_cast<float>(value);
}

std::string floating_bytes(const Tensor& tensor) {
  const FloatingElements data(tensor);
  if (tensor.has_raw_data())
    return tensor.raw_data();
  std::string packed(data.size() * data.width(), '\0');
  for (std::size_t i = 0; i < data.size(); ++i)
    data.copy_element(i, packed.data() + i * data.width());
  return packed;
}

void infer_shapes(Model& model) {
  mmltk_onnx::shape_inference::InferShapes(model, mmltk_onnx::OpSchemaRegistry::Instance());
}

// RF-DETR TensorRT deployment algorithm. Copyright (c) 2025 Roboflow. Apache-2.0, see NOTICE.
void drop_unread_initializers(Graph& graph, Names candidates) {
  visit_graphs(std::as_const(graph), [&](const Graph& scope) {
    for (const auto& node : scope.node())
      for (const auto& input : node.input())
        candidates.erase(input);
    for (const auto* values : {&scope.input(), &scope.output()})
      for (const auto& value : *values)
        candidates.erase(value.name());
  });
  for (int i = graph.initializer_size() - 1; i >= 0; --i) {
    if (candidates.contains(graph.initializer(i).name()))
      graph.mutable_initializer()->DeleteSubrange(i, 1);
  }
}
}  // namespace mmltk::backend::models::rfdetr::precision
