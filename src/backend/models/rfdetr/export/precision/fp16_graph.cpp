// FP16 tensor conversion and the blocked operator policy follow onnxconverter-common 1.16.0.
// MIT License
//
//     Copyright (c) Microsoft Corporation. All rights reserved.
//
//     Permission is hereby granted, free of charge, to any person obtaining a copy
//     of this software and associated documentation files (the "Software"), to deal
//     in the Software without restriction, including without limitation the rights
//     to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
//     copies of the Software, and to permit persons to whom the Software is
//     furnished to do so, subject to the following conditions:
//
//     The above copyright notice and this permission notice shall be included in all
//     copies or substantial portions of the Software.
//
//     THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
//     IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
//     FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
//     AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
//     LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
//     OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
//     SOFTWARE
#include "precision_graph.h"
#include "graph/onnx_graph.h"
#include <google/protobuf/repeated_ptr_field.h>
#include <algorithm>
#include <bit>
#include <stdfloat>
#include <cmath>
#include <cstring>
#include <functional>
#include <queue>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace mmltk::backend::models::rfdetr::precision {
namespace {
/// Tracks declared element types by value name while visiting graph scopes.
using Types = std::unordered_map<std::string, int>;
/// ONNX element codes used when assigning floating storage.
using DataType = mmltk_onnx::TensorProto_DataType;

/// Describes the physical representation of an originally FLOAT binding.
struct FloatValue {
  /// Element type visible to consumers after conversion.
  DataType storage = Tensor::FLOAT16;
  /// Original constant associated with the binding, when applicable.
  const Tensor* initializer = nullptr;
};

/// Scoped floating bindings inherited by nested graph conversions.
using FloatValues = std::unordered_map<std::string, FloatValue>;
/// Initializer identities that must retain full precision.
using RetainedInitializers = std::unordered_set<const Tensor*>;

/// Identifies operations requiring full-precision float inputs during conversion.
bool blocked(const Node& n) {
  return one_of(n.op_type(), {"ArrayFeatureExtractor",
                              "Binarizer",
                              "CastMap",
                              "CategoryMapper",
                              "DictVectorizer",
                              "FeatureVectorizer",
                              "Imputer",
                              "LabelEncoder",
                              "LinearClassifier",
                              "LinearRegressor",
                              "Normalizer",
                              "OneHotEncoder",
                              "RandomUniformLike",
                              "SVMClassifier",
                              "SVMRegressor",
                              "Scaler",
                              "TreeEnsembleClassifier",
                              "TreeEnsembleRegressor",
                              "ZipMap",
                              "NonMaxSuppression",
                              "TopK",
                              "RoiAlign",
                              "Resize",
                              "Range",
                              "CumSum",
                              "Min",
                              "Max",
                              "Upsample"});
}

/// Clamps nonzero finite magnitudes to the interval from 1e-7 through 1e4 before converting to
/// signed binary16 bits.
std::uint16_t half_bits(float x) {
  if (std::isfinite(x) && x != 0)
    x = std::copysign(std::clamp(std::abs(x), 1e-7F, 1e4F), x);
  return std::bit_cast<std::uint16_t>(static_cast<std::float16_t>(x));
}

/// Rewrites FLOAT tensor payloads into half precision while accommodating typed and raw storage.
void cast_tensor(Tensor& t) {
  if (t.data_type() != Tensor::FLOAT)
    return;
  const FloatingElements data(t);
  if (!t.has_raw_data()) {
    t.mutable_int32_data()->Reserve(t.float_data_size());
    for (float x : t.float_data())
      t.add_int32_data(half_bits(x));
    t.clear_float_data();
  } else {
    std::string converted(data.size() * sizeof(std::uint16_t), '\0');
    for (std::size_t i = 0; i < data.size(); ++i) {
      auto bits = half_bits(data[i]);
      std::memcpy(converted.data() + i * sizeof(bits), &bits, sizeof(bits));
    }
    t.set_raw_data(std::move(converted));
  }
  t.set_data_type(Tensor::FLOAT16);
}

/// Updates a value declaration only when its element type matches the expected source.
void change_float(Value& value, int from, int to) {
  if (value.type().tensor_type().elem_type() == from)
    value.mutable_type()->mutable_tensor_type()->set_elem_type(to);
}

/// Appends an explicit conversion between named tensors at a precision boundary.
void append_cast(google::protobuf::RepeatedPtrField<Node>& nodes, std::string name,
                 const std::string& input, const std::string& output, DataType type) {
  integer_attribute(append_op(nodes, "Cast", std::move(name), {input}, output), "to", type);
}

/// Creates cast nodes with names unique within one graph scope.
class ScopeCasts final {
public:
  /// Collects existing node names from the borrowed scope.
  explicit ScopeCasts(Graph& graph) : graph_(graph) {
    for (const auto& n : graph.node())
      names_.insert(n.name());
  }

  /// Adds a cast between named values and resolves any operation name collision.
  void add(const std::string& input, const std::string& output, DataType type,
           std::string preferred_name) {
    append_cast(*graph_.mutable_node(), unique_name(std::move(preferred_name), names_), input,
                output, type);
  }

private:
  /// Graph receiving the inserted conversions.
  Graph& graph_;
  /// Occupied operation identifiers in this scope.
  Names names_;
};

/// Redirects reads of a value while respecting bindings in nested graphs.
void rename_uses(Graph& graph, const std::string& old, const std::string& replacement) {
  for (auto& n : *graph.mutable_node()) {
    for (auto& input : *n.mutable_input())
      if (input == old)
        input = replacement;
    visit_child_graphs(*n.mutable_attribute(), [&](Graph& nested) {
      auto shadows = [&](const auto& val) {
        return val.name() == old;
      };
      if (std::ranges::any_of(nested.input(), shadows) ||
          std::ranges::any_of(nested.initializer(), shadows))
        return;
      for (const auto& local : nested.node())
        if (std::ranges::find(local.output(), old) != local.output().end())
          return;
      rename_uses(nested, old, replacement);
      for (auto& output : *nested.mutable_output())
        if (output.name() == old)
          output.set_name(replacement);
      for (auto& v : *nested.mutable_value_info())
        if (v.name() == old)
          v.set_name(replacement);
    });
  }
}

/// Looks up the declared element type for a value in the current scope.
int declared(const Types& types, const std::string& name) {
  auto found = types.find(name);
  return found == types.end() ? Tensor::UNDEFINED : found->second;
}

/// Extracts conversion information from a candidate cast operation.
void cast_info(Graph& g, const Index& original, const std::string& source, const std::string& name,
               int dtype) {
  auto* info = g.add_value_info();
  if (const auto* declaration = original.declaration(source))
    *info = *declaration;
  info->set_name(name);
  info->mutable_type()->mutable_tensor_type()->set_elem_type(dtype);
}

/// Finds constants needed in full precision and propagates unresolved captures to enclosing scopes.
Names collect_retained(const Graph& g, RetainedInitializers& retained) {
  Names needs_float;
  for (const auto& n : g.node()) {
    if (blocked(n))
      needs_float.insert(n.input().begin(), n.input().end());
    visit_child_graphs(n.attribute(), [&](const Graph& nested) {
      needs_float.merge(collect_retained(nested, retained));
    });
  }
  for (const auto& t : g.initializer())
    if (needs_float.erase(t.name()))
      retained.insert(&t);
  for (const auto& v : g.input())
    needs_float.erase(v.name());
  for (const auto& n : g.node())
    for (const auto& out : n.output())
      needs_float.erase(out);
  return needs_float;
}

/// Converts eligible floating bindings and inserts precision boundaries while tracking nested
/// captures.
void convert_scope(Graph& g, FloatValues values, const RetainedInitializers& retained, Names& taken,
                   ScopeCasts& casts, bool top) {
  const Index original(g);
  Names graph_inputs;
  // A local declaration of a captured value describes the same binding.
  // Only inputs, initializers and produced values introduce definitions.
  for (auto& v : *g.mutable_input()) {
    graph_inputs.insert(v.name());
    values.erase(v.name());
  }
  std::erase_if(values,
                [&](const auto& entry) { return original.producer(entry.first) != nullptr; });
  original.visit_declarations([&](const Value& value) {
    if (value.type().tensor_type().elem_type() == Tensor::FLOAT)
      values.try_emplace(value.name());
  });
  for (auto& v : *g.mutable_input())
    change_float(v, Tensor::FLOAT, Tensor::FLOAT16);
  for (auto& t : *g.mutable_initializer()) {
    values.erase(t.name());
    if (t.data_type() != Tensor::FLOAT)
      continue;
    auto& binding = values[t.name()];
    if (graph_inputs.contains(t.name()) && top)
      continue;  // The FP32 public binding supplies the default.
    if (retained.contains(&t) && !graph_inputs.contains(t.name()))
      binding = {Tensor::FLOAT, &t};
    else
      cast_tensor(t);
  }
  for (const auto& n : g.node()) {
    if (n.op_type() == "LayerNormalization" &&
        integer(n, "stash_type", Tensor::FLOAT) == Tensor::FLOAT)
      for (int i = 1; i < n.output_size(); ++i)
        if (!n.output(i).empty())
          values[n.output(i)] = {Tensor::FLOAT, nullptr};
  }
  for (auto& v : *g.mutable_value_info())
    if (const auto it = values.find(v.name()); it != values.end())
      change_float(v, Tensor::FLOAT, it->second.storage);
  std::unordered_map<std::string, std::string> half_initializers;
  // Operation operands and positional subgraph results cross the same type
  // boundary. Initializers use the pinned constant clamp, including when the
  // first half reader is a graph result. Runtime values get an explicit Cast.
  const auto bridge = [&](const std::string& name, const FloatValue& binding, DataType target,
                          std::string value_name, std::string cast_name, bool declare_result) {
    if (binding.initializer) {
      auto [alias, first] = half_initializers.try_emplace(name);
      if (first) {
        alias->second = unique_name(name + "_fp16_constant", taken);
        auto& copy = *g.add_initializer();
        copy = *binding.initializer;
        copy.set_name(alias->second);
        cast_tensor(copy);
      }
      return alias->second;
    }
    auto result = unique_name(std::move(value_name), taken);
    if (cast_name.empty())
      cast_name = "Cast_" + result;
    casts.add(name, result, target, std::move(cast_name));
    if (declare_result)
      cast_info(g, original, name, result, target);
    return result;
  };
  const int original_count = g.node_size();
  for (int k = 0; k < original_count; ++k) {
    auto& n = *g.mutable_node(k);
    const bool fp32 = blocked(n);
    const auto target = fp32 ? Tensor::FLOAT : Tensor::FLOAT16;
    for (int i = 0; i < n.input_size(); ++i) {
      const auto& name = n.input(i);
      const auto binding = values.find(name);
      if (binding == values.end() || binding->second.storage == target)
        continue;
      const auto slot = std::to_string(i);
      n.set_input(i, bridge(name, binding->second, target, n.name() + "_input_cast_" + slot,
                            n.name() + "_input_cast" + slot, true));
    }
    if (fp32) {
      for (int i = 0; i < n.output_size(); ++i) {
        const auto out = n.output(i);
        if (!values.contains(out))
          continue;
        const auto inner = unique_name(n.name() + "_output_cast_" + std::to_string(i), taken);
        n.set_output(i, inner);
        casts.add(inner, out, Tensor::FLOAT16, n.name() + "_output_cast" + std::to_string(i));
        cast_info(g, original, out, inner, Tensor::FLOAT);
      }
    } else {
      for (auto& a : *n.mutable_attribute()) {
        if (n.op_type() == "Constant" &&
            (a.name() == "value_float" || a.name() == "value_floats")) {
          Tensor value;
          value.set_data_type(Tensor::FLOAT);
          if (a.name() == "value_float")
            value.add_float_data(a.f());
          else {
            value.add_dims(a.floats_size());
            *value.mutable_float_data() = a.floats();
          }
          a.Clear();
          a.set_name("value");
          a.set_type(Attribute::TENSOR);
          a.mutable_t()->Swap(&value);
        }
        visit_dense_tensors(a, cast_tensor);
      }
      visit_child_graphs(*n.mutable_attribute(), [&](Graph& nested) {
        ScopeCasts nested_casts(nested);
        convert_scope(nested, values, retained, taken, nested_casts, false);
      });
    }
  }
  for (auto& result : *g.mutable_output()) {
    const auto binding = values.find(result.name());
    if (binding == values.end())
      continue;
    const auto type = top ? binding->second.storage : Tensor::FLOAT16;
    if (type != binding->second.storage)
      result.set_name(
          bridge(result.name(), binding->second, type, result.name() + "_fp16_result", {}, false));
    change_float(result, Tensor::FLOAT, type);
  }
}

/// Restores dependency order after adding conversion operations.
Names order_graph(Graph& graph) {
  std::unordered_map<std::string, int> producers;
  Names local, captures;
  for (const auto& t : graph.initializer())
    local.insert(t.name());
  for (const auto& v : graph.input())
    local.insert(v.name());
  for (int i = 0; i < graph.node_size(); ++i)
    for (const auto& output : graph.node(i).output())
      if (!output.empty())
        producers.emplace(output, i);
  std::vector<int> pending(graph.node_size());
  std::vector<std::vector<int>> users(graph.node_size());
  std::priority_queue<int, std::vector<int>, std::greater<>> ready;
  for (int i = 0; i < graph.node_size(); ++i) {
    auto& n = *graph.mutable_node(i);
    Names inputs(n.input().begin(), n.input().end());
    visit_child_graphs(*n.mutable_attribute(),
                       [&](Graph& nested) { inputs.merge(order_graph(nested)); });
    for (const auto& key : inputs) {
      if (key.empty())
        continue;
      if (auto it = producers.find(key); it != producers.end()) {
        ++pending[i];
        users[it->second].push_back(i);
      } else if (!local.contains(key))
        captures.insert(key);
    }
    if (!pending[i])
      ready.push(i);
  }
  for (const auto& out : graph.output())
    if (!producers.contains(out.name()) && !local.contains(out.name()))
      captures.insert(out.name());
  google::protobuf::RepeatedPtrField<Node> ordered;
  ordered.Reserve(graph.node_size());
  while (!ready.empty()) {
    int i = ready.top();
    ready.pop();
    ordered.Add()->Swap(graph.mutable_node(i));
    for (auto after : users[i])
      if (--pending[after] == 0)
        ready.push(after);
  }
  if (ordered.size() != graph.node_size())
    throw std::invalid_argument("cyclic ONNX graph during precision conversion: " + graph.name());
  graph.mutable_node()->Swap(&ordered);
  return captures;
}

/// Eliminates redundant conversion pairs and their obsolete value declarations.
void remove_roundtrips(Graph& graph) {
  const Index index(graph);
  Names captured, erase;
  for (const auto& n : graph.node())
    visit_child_graphs(n.attribute(), [&](const Graph& g) {
      visit_graphs(g, [&](const Graph& nested) {
        for (const auto& reader : nested.node())
          captured.insert(reader.input().begin(), reader.input().end());
        for (const auto& out : nested.output())
          captured.insert(out.name());
      });
    });
  for (const auto& first : graph.node()) {
    if (first.op_type() != "Cast" || first.input_size() != 1 || first.output_size() != 1 ||
        integer(first, "to", 0) != Tensor::FLOAT16)
      continue;
    const auto& mid = first.output(0);
    const auto readers = index.readers(mid);
    const auto* source = index.producer(first.input(0));
    if ((source && source->op_type() == "Constant") || readers.size() != 1 ||
        index.is_output(mid) || captured.contains(mid))
      continue;
    const auto& next = *readers.front().node;
    if (next.op_type() != "Cast" || next.output_size() != 1 ||
        integer(next, "to", 0) != Tensor::FLOAT || index.is_output(next.output(0)) ||
        captured.contains(next.output(0)))
      continue;
    // Preserve casts of integers and converted FP16 data. Only the blocked
    // FP32 islands have a genuinely redundant FP32 -> FP16 -> FP32 bridge.
    const auto* declaration = index.declaration(first.input(0));
    if (!declaration || declaration->type().tensor_type().elem_type() != Tensor::FLOAT)
      continue;
    rename_uses(graph, next.output(0), first.input(0));
    erase.insert(mid);
    erase.insert(next.output(0));
  }
  for (int i = graph.node_size() - 1; i >= 0; --i)
    if (graph.node(i).output_size() == 1 && erase.contains(graph.node(i).output(0)))
      graph.mutable_node()->DeleteSubrange(i, 1);
  for (int i = graph.value_info_size() - 1; i >= 0; --i)
    if (erase.contains(graph.value_info(i).name()))
      graph.mutable_value_info()->DeleteSubrange(i, 1);
}

/// Aligns cast destinations with declared half-precision results in each scope.
void retarget(Graph& graph, Types scope) {
  for (const auto* list : {&graph.value_info(), &graph.output()})
    for (const auto& v : *list)
      scope[v.name()] = v.type().tensor_type().elem_type();
  for (auto& n : *graph.mutable_node()) {
    if (n.op_type() == "Cast" && n.output_size() == 1 &&
        declared(scope, n.output(0)) == Tensor::FLOAT16)
      for (auto& a : *n.mutable_attribute())
        if (a.name() == "to" && a.i() == Tensor::FLOAT)
          a.set_i(Tensor::FLOAT16);
    visit_child_graphs(*n.mutable_attribute(), [&](Graph& nested) { retarget(nested, scope); });
  }
}

/// Restores FLOAT graph interfaces using internal half-precision values and explicit casts.
void restore_io(Graph& g, Names& taken, ScopeCasts& casts) {
  Names inputs, boundary;
  for (auto& v : *g.mutable_input()) {
    inputs.insert(v.name());
    boundary.insert(v.name());
    if (v.type().tensor_type().elem_type() != Tensor::FLOAT16)
      continue;
    const auto inner = unique_name(v.name() + "_fp16", taken);
    rename_uses(g, v.name(), inner);
    casts.add(v.name(), inner, Tensor::FLOAT16, "Cast_" + inner + "_in");
    for (int i = g.node_size() - 1; i > 0; --i)
      g.mutable_node()->SwapElements(i, i - 1);
    change_float(v, Tensor::FLOAT16, Tensor::FLOAT);
  }
  for (auto& v : *g.mutable_output()) {
    boundary.insert(v.name());
    if (v.type().tensor_type().elem_type() != Tensor::FLOAT16)
      continue;
    if (!inputs.contains(v.name())) {
      const auto inner = unique_name(v.name() + "_fp16", taken);
      bool bound = false;
      for (auto& n : *g.mutable_node())
        for (auto& out : *n.mutable_output())
          if (out == v.name()) {
            out = inner;
            bound = true;
          }
      for (auto& t : *g.mutable_initializer())
        if (t.name() == v.name()) {
          t.set_name(inner);
          bound = true;
        }
      if (!bound)
        throw std::invalid_argument("graph output has no definition: " + v.name());
      rename_uses(g, v.name(), inner);
      casts.add(inner, v.name(), Tensor::FLOAT, "Cast_" + inner + "_out");
    }
    change_float(v, Tensor::FLOAT16, Tensor::FLOAT);
  }
  for (int i = g.value_info_size() - 1; i >= 0; --i)
    if (boundary.contains(g.value_info(i).name()))
      g.mutable_value_info()->DeleteSubrange(i, 1);
}
}  // namespace

void convert_fp16(Model& model) {
  infer_shapes(model);
  visit_graphs(model.graph(), [](const Graph& graph) {
    for (const auto* values : {&graph.input(), &graph.output(), &graph.value_info()})
      for (const auto& value : *values)
        if (value.type().tensor_type().elem_type() == Tensor::FLOAT16)
          throw std::invalid_argument("source already computes FP16: " + value.name());
  });
  auto& g = *model.mutable_graph();
  auto taken = tensor_names(g);
  RetainedInitializers retained;
  collect_retained(g, retained);
  ScopeCasts casts(g);
  convert_scope(g, {}, retained, taken, casts, true);
  order_graph(g);
  retarget(g, {});
  remove_roundtrips(g);
  restore_io(g, taken, casts);
  order_graph(g);
}

void preserve_attention_accumulation(Model& model) {
  // Strongly typed TensorRT recognizes this cast pattern as FP16 operands with
  // FP32 accumulation. Without it, fused attention scaling can overflow a half
  // accumulator even when the scaled score is representable in FP16.
  // Apply after Q/DQ insertion so calibrated operands retain their half types.
  visit_graphs(*model.mutable_graph(), [](Graph& graph) {
    const Index index(graph);
    auto names = tensor_names(graph);
    Names operations;
    for (const auto& node : graph.node())
      operations.insert(node.name());
    google::protobuf::RepeatedPtrField<Node> nodes;
    const auto cast = [&](const std::string& input, const std::string& output, DataType type) {
      append_cast(nodes, unique_name(output + "_cast", operations), input, output, type);
    };
    for (const auto& original : graph.node()) {
      const auto origin = native_origin(original);
      const auto* output =
          original.output_size() == 1 ? index.declaration(original.output(0)) : nullptr;
      if (original.op_type() != "MatMul" || original.input_size() != 2 || !origin ||
          !one_of(origin->operation, {"aten::_scaled_dot_product_attention_math",
                                      "aten::scaled_dot_product_attention"}) ||
          !output || output->type().tensor_type().elem_type() != Tensor::FLOAT16) {
        *nodes.Add() = original;
        continue;
      }
      auto node = original;
      for (int slot = 0; slot < 2; ++slot) {
        auto value = unique_name(node.input(slot) + "_accumulator", names);
        cast(node.input(slot), value, Tensor::FLOAT);
        cast_info(graph, index, node.input(slot), value, Tensor::FLOAT);
        node.set_input(slot, std::move(value));
      }
      const auto result = node.output(0), accumulated = unique_name(result + "_accumulator", names);
      cast_info(graph, index, result, accumulated, Tensor::FLOAT);
      node.set_output(0, accumulated);
      *nodes.Add() = std::move(node);
      cast(accumulated, result, Tensor::FLOAT16);
    }
    graph.mutable_node()->Swap(&nodes);
  });
}
}  // namespace mmltk::backend::models::rfdetr::precision
