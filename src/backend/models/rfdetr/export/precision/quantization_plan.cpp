// RF-DETR TensorRT deployment algorithm. Copyright (c) 2025 Roboflow. Apache-2.0, see NOTICE.
#include "quantization_plan.h"
#include "graph/onnx_graph.h"
#include "precision_graph.h"
#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstring>
#include <deque>
#include <limits>
#include <optional>
#include <stdexcept>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace mmltk::backend::models::rfdetr::precision {
namespace {
/// Recognizes a matrix or convolution operation with a constant weight operand.
bool holds_weight(const Node& n, const Index& index) {
  return one_of(n.op_type(), {"MatMul", "Gemm", "Conv"}) && n.input_size() > 1 &&
         index.constant(n.input(1));
}

/// Requires a named weighted operation with supported tensor rank and matrix orientation.
bool eligible_weight(const Node& n, const Index& index) {
  return !n.name().empty() && holds_weight(n, index) &&
         index.constant(n.input(1))->dims_size() == (n.op_type() == "Conv" ? 4 : 2) &&
         (n.op_type() != "Gemm" || !integer(n, "transA", 0));
}

/// Recognizes encoder and transformer decoder scopes in either naming convention.
bool region(std::string_view name, bool native) {
  return encoder_region(name, native) ||
         name.starts_with(native ? "transformer.decoder." : "/transformer/decoder/");
}

/// Keeps both MLP projections in the first six PE encoder blocks in floating point.
bool float_pe_mlp(std::string_view name, bool native) {
  const std::string_view prefix =
      native ? "backbone.0.encoder.model.blocks." : "/backbone/backbone.0/encoder/blocks.";
  if (!name.starts_with(prefix))
    return false;
  name.remove_prefix(prefix.size());
  unsigned block;
  const auto [end, error] = std::from_chars(name.data(), name.data() + name.size(), block);
  if (error != std::errc{} || block >= 6)
    return false;
  std::string_view rest(end, name.data() + name.size());
  return native ? (rest == ".mlp.fc1" || rest == ".mlp.fc2")
                : (rest.starts_with("/mlp/fc1/") || rest.starts_with("/mlp/fc2/"));
}

/// Recognizes shape and indexing operations whose first input carries the data dependency.
bool data_only(const Node& n) {
  return one_of(n.op_type(), {"Gather", "Reshape", "Slice", "Split", "Squeeze", "Unsqueeze"});
}

/// Traces activation paths upstream to a candidate projection or the full set of reaching weights.
Names projections(std::vector<std::string> frontier, const Index& index, bool reaching) {
  Names found;
  std::unordered_set<const Node*> seen;
  while (!frontier.empty()) {
    const auto* n = index.producer(frontier.back());
    frontier.pop_back();
    if (!n || !seen.insert(n).second)
      continue;
    if (reaching ? holds_weight(*n, index) : eligible_weight(*n, index)) {
      found.insert(n->name());
      if (!reaching)
        break;
      continue;
    }
    if (reaching ? one_of(n->op_type(), {"Shape", "Size"})
                 : !(data_only(*n) ||
                     one_of(n->op_type(), {"Add", "Cast", "Div", "Identity", "Mul", "Transpose"})))
      continue;
    for (int i = 0; i < n->input_size() && (!data_only(*n) || i == 0); ++i)
      if (!n->input(i).empty() && !index.constant(n->input(i)))
        frontier.push_back(n->input(i));
  }
  return found;
}

/// Finds the score product underlying a candidate attention softmax.
const Node* scores_of(const Node& soft, const Index& index) {
  std::deque<std::string> queue{soft.input(0)};
  std::unordered_set<const Node*> seen;
  while (!queue.empty()) {
    const auto* n = index.producer(queue.front());
    queue.pop_front();
    if (!n || !seen.insert(n).second)
      continue;
    if (n->op_type() == "MatMul" && n->input_size() == 2 && !index.constant(n->input(0)) &&
        !index.constant(n->input(1)))
      return n;
    if (one_of(n->op_type(), {"Add", "Cast", "Div", "Mul", "Sub", "Where"}))
      for (const auto& in : n->input())
        if (!in.empty() && !index.constant(in))
          queue.push_back(in);
  }
  return nullptr;
}

/// Checks a scalar constant against the expected value in a graph pattern.
bool constant_is(const Index& index, const std::string& name, double expected, int type,
                 bool scalar = true) {
  const auto* t = index.constant(name);
  if (!t || t->data_type() != type || element_count(*t) != 1 || (scalar && t->dims_size() != 0))
    return false;
  if (type == Tensor::INT64)
    return static_cast<double>(integers(*t)[0]) == expected;
  const auto x = FloatingElements(*t)[0];
  return x == expected && std::signbit(x) == std::signbit(expected);
}

/// Checks that an operation belongs to the same native scaled attention call.
bool same_sdpa(const Node& node, const Origin& expected) {
  const auto origin = native_origin(node);
  return origin && origin->module == expected.module && origin->operation == expected.operation;
}

/// Recognizes the native attention guard sequence around a normalized score tensor.
bool native_guard(const Node& soft, const Node& gate, const Index& index) {
  const auto origin = native_origin(soft);
  if (!origin ||
      !one_of(origin->operation,
              {"aten::_scaled_dot_product_attention_math", "aten::scaled_dot_product_attention"}) ||
      !same_sdpa(gate, *origin) || gate.op_type() != "Where" || gate.input_size() != 3 ||
      gate.output_size() != 1 || gate.input(2) != soft.output(0) ||
      !constant_is(index, gate.input(1), 0, Tensor::FLOAT) || integer(soft, "axis", -1) != -1)
    return false;
  const auto producer = [&](const std::string& name, std::string_view op,
                            int arity) -> const Node* {
    const auto* node = index.producer(name);
    return node && node->op_type() == op && node->input_size() == arity && same_sdpa(*node, *origin)
               ? node
               : nullptr;
  };
  const auto* equal = producer(gate.input(0), "Equal", 2);
  if (!equal || !constant_is(index, equal->input(1), 1, Tensor::INT64))
    return false;
  const auto* reduce = producer(equal->input(0), "ReduceMin", 2);
  if (!reduce || integer(*reduce, "keepdims", 1) != 1 ||
      !constant_is(index, reduce->input(1), -1, Tensor::INT64, false) ||
      index.constant(reduce->input(1))->dims_size() != 1)
    return false;
  const auto* cast = producer(reduce->input(0), "Cast", 1);
  if (!cast || integer(*cast, "to", 0) != Tensor::INT64)
    return false;
  const auto* neg_inf = producer(cast->input(0), "Equal", 2);
  return neg_inf && neg_inf->input(0) == soft.input(0) &&
         constant_is(index, neg_inf->input(1), -std::numeric_limits<double>::infinity(),
                     Tensor::FLOAT);
}

/// Finds the context matrix product consuming normalized attention probabilities.
const Node* context_of(const Node& soft, const Index& index, bool native) {
  auto tensor = soft.output(0);
  if (native) {
    const auto guard = index.readers(tensor);
    if (index.is_output(tensor) || guard.size() != 1 ||
        !native_guard(soft, *guard.front().node, index))
      return nullptr;
    const auto& gated = guard.front().node->output(0);
    const auto readers = index.readers(gated);
    if (index.is_output(gated) || readers.size() != 1)
      return nullptr;
    const auto& [context, slot] = readers.front();
    return slot == 0 && context->op_type() == "MatMul" && context->input_size() == 2 &&
                   same_sdpa(*context, *native_origin(soft))
               ? context
               : nullptr;
  }
  Names visited;
  while (!index.is_output(tensor) && visited.insert(tensor).second) {
    const auto readers = index.readers(tensor);
    if (readers.size() != 1)
      break;
    const auto& [reader, slot] = readers.front();
    if (reader->op_type() == "MatMul" && slot == 0 && reader->input_size() == 2)
      return reader;
    if (!one_of(reader->op_type(), {"Cast", "Identity"}) || slot != 0 || reader->output_size() != 1)
      break;
    tensor = reader->output(0);
  }
  return nullptr;
}

/// Tests whether a candidate probability path reaches an activation matrix multiplication.
bool feeds_matmul(const Node& soft, const Index& index) {
  std::vector<std::string> todo{soft.output(0)};
  std::unordered_set<const Node*> seen;
  while (!todo.empty()) {
    auto readers = index.readers(todo.back());
    todo.pop_back();
    for (const auto& [reader, slot] : readers) {
      if (!seen.insert(reader).second)
        continue;
      const bool constant = std::ranges::any_of(
          reader->input(), [&](const auto& i) { return index.constant(i) != nullptr; });
      if (reader->op_type() == "MatMul" && !constant)
        return true;
      if (!constant || !one_of(reader->op_type(), {"MatMul", "Gemm", "Conv"}))
        todo.insert(todo.end(), reader->output().begin(), reader->output().end());
    }
  }
  return false;
}

/// Locates a downstream output projection for a context product.
const Node* output_projection(const Node& context, const Index& index) {
  auto tensor = context.output(0);
  for (int i = 0; i < 4; ++i) {
    const auto readers = index.readers(tensor);
    if (readers.size() != 1 || readers.front().slot != 0)
      break;
    auto* n = readers.front().node;
    if (eligible_weight(*n, index))
      return n;
    if (!one_of(n->op_type(), {"Transpose", "Reshape"}) || n->output_size() != 1)
      break;
    tensor = n->output(0);
  }
  return nullptr;
}

/// Groups an attention computation with its projection dependencies and eligibility.
struct Attention {
  /// Operation producing the attention score matrix.
  const Node* scores;
  /// Operation combining normalized scores with the value tensor.
  const Node* context;
  /// Downstream projection, if recognized.
  const Node* output;
  /// Candidate query, key, value and output projection names.
  Names projected;
  /// Weighted operations contributing data to the attention inputs.
  Names reaching;
  /// Indicates whether shape, scope, naming and origin checks permit the block.
  bool eligible;
};

/// Discovers complete attention structures and rejects unrecognized softmax paths feeding
/// activation products.
std::vector<Attention> attention_blocks(const Graph& g, const Index& index, bool native) {
  std::vector<Attention> result;
  for (const auto& n : g.node()) {
    if (n.op_type() != "Softmax" || n.input_size() != 1 || n.output_size() != 1)
      continue;
    const auto* scores = scores_of(n, index);
    if (native && scores) {
      const auto origin = native_origin(n);
      const auto* before = index.producer(n.input(0));
      const bool linked =
          before == scores ||
          (before && before->op_type() == "Add" && before->input_size() == 2 &&
           before->input(0) == scores->output(0) && origin && same_sdpa(*before, *origin));
      if (!linked || !origin || !same_sdpa(*scores, *origin))
        scores = nullptr;
    }
    const auto* context = context_of(n, index, native);
    if (!context || !scores || index.constant(context->input(1))) {
      if (feeds_matmul(n, index))
        throw std::invalid_argument("unrecognized attention Softmax feeding activation MatMul: " +
                                    n.name());
      continue;
    }
    const auto origin = native_origin(*scores);
    const auto* out = output_projection(*context, index);
    const auto query = index.shape(scores->input(0)), shape = index.shape(scores->output(0));
    const bool good_shape = !query.empty() &&
                            (query.back() == 16 || query.back() == 32 || query.back() == 64) &&
                            shape.size() >= 2 && shape.back() > 0 && shape.back() <= 325 &&
                            shape[shape.size() - 2] > 0 && shape[shape.size() - 2] <= 325;
    const bool in_region = native ? origin && encoder_region(origin->module, true) &&
                                        same_sdpa(n, *origin) && same_sdpa(*context, *origin)
                                  : encoder_region(scores->name(), false);
    std::vector<std::string> sources{scores->input(0), scores->input(1), context->input(1)};
    Names qkv, reaching;
    bool proven_native = out && !weight_module(*out).empty();
    for (const auto& s : sources) {
      qkv.merge(projections({s}, index, false));
      auto data_weights = projections({s}, index, true);
      proven_native = proven_native && !data_weights.empty();
      reaching.merge(data_weights);
    }
    if (out)
      qkv.insert(out->name());
    result.push_back({scores, context, out, std::move(qkv), std::move(reaching),
                      good_shape && in_region && (!native || proven_native) &&
                          index.unique_position(scores->name()) &&
                          index.unique_position(context->name())});
  }
  return result;
}

/// Finds graph successors associated with the supported GELU structure.
Names gelu_successors(const Node& n, const Index& index) {
  Names result;
  std::vector<std::pair<std::string, bool>> todo{{n.output(0), false}};
  std::array<std::unordered_set<const Node*>, 2> seen;
  while (!todo.empty()) {
    auto [tensor, gelu] = std::move(todo.back());
    todo.pop_back();
    for (auto [reader, slot] : index.readers(tensor)) {
      if (!seen[gelu].insert(reader).second)
        continue;
      if (!holds_weight(*reader, index) &&
          one_of(reader->op_type(), {"Add", "Div", "Erf", "Gelu", "Mul"})) {
        for (const auto& out : reader->output())
          todo.emplace_back(out, gelu || one_of(reader->op_type(), {"Erf", "Gelu"}));
      } else if (gelu)
        result.insert(reader->name());
    }
  }
  return result;
}

/// Checks that every required operation name occurs in the selected set.
bool subset(const Names& subset, const Names& full) {
  return std::ranges::all_of(subset, [&](const auto& key) { return full.contains(key); });
}

/// Requires an FP32 weight tensor containing only finite values.
void verify_finite(const Tensor& t, const std::string& node) {
  if (t.data_type() != Tensor::FLOAT)
    throw std::invalid_argument("planned weight must be FP32: " + node);
  const FloatingElements data(t);
  for (std::size_t i = 0; i < data.size(); ++i)
    if (!std::isfinite(data[i]))
      throw std::invalid_argument("nonfinite planned weight: " + node);
}

/// Selects normalization outputs whose projection consumers can be rescaled together safely.
std::vector<SmoothingNorm> smoothing_norms(const Graph& graph, const Index& index, bool native,
                                           const Names& weighted) {
  Names exposed;
  visit_graphs(graph, [&](const Graph& child) {
    if (&child == &graph)
      return;
    for (const auto& n : child.node())
      exposed.insert(n.input().begin(), n.input().end());
    for (const auto& out : child.output())
      exposed.insert(out.name());
  });
  std::vector<SmoothingNorm> result;
  for (const auto& node : graph.node()) {
    if (node.op_type() != "LayerNormalization" || !standard_domain(node.domain()) ||
        node.input_size() != 3 || node.output_size() < 1 || !index.unique_position(node.name()) ||
        integer(node, "axis", -1) != -1)
      continue;
    const auto origin = native_origin(node);
    if (!(native ? origin && encoder_region(origin->module, true)
                 : encoder_region(node.name(), false)))
      continue;
    const auto& output = node.output(0);
    if (index.is_output(output) || exposed.contains(output))
      continue;
    const auto* scale = index.constant(node.input(1));
    const auto* bias = index.constant(node.input(2));
    if (!scale || !bias || scale->dims_size() != 1 || scale->dims(0) <= 0 ||
        !std::ranges::equal(scale->dims(), bias->dims()))
      continue;
    SmoothingNorm norm{node.name(), output, scale->dims(0), {}};
    bool selected = false;
    for (const auto [reader, slot] : index.readers(output)) {
      const auto* weight = reader->input_size() == 2 ? index.constant(reader->input(1)) : nullptr;
      if (slot != 0 || reader->op_type() != "MatMul" || !standard_domain(reader->domain()) ||
          !index.unique_position(reader->name()) || !weight || weight->dims_size() != 2 ||
          weight->dims(0) != norm.channels || weight->dims(1) <= 0) {
        selected = false;
        break;
      }
      selected |= weighted.contains(reader->name());
      norm.readers.push_back({reader->name(), weight->dims(1)});
    }
    if (selected)
      result.push_back(std::move(norm));
  }
  return result;
}

/// Identifies MLP bias additions eligible for channel-wise quantization correction.
std::vector<MlpBias> bias_targets(const Index& index, bool native,
                                  std::span<const PlannedWeight> weights,
                                  const std::unordered_map<std::string, Names>& successors) {
  Names layers;
  for (const auto& weight : weights) {
    const auto& node = index.require_operation(weight.node);
    if (node.op_type() != "MatMul" ||
        !encoder_region(native ? weight_module(node) : std::string_view(node.name()), native))
      continue;
    // The fixed point retains a projection only when all its GELU successors remain planned.
    const auto& second = successors.at(weight.node);
    if (!second.empty()) {
      layers.insert(node.name());
      layers.insert(second.begin(), second.end());
    }
  }
  std::vector<MlpBias> biases;
  for (const auto& weight : weights) {
    if (!layers.contains(weight.node))
      continue;
    const auto& node = index.require_operation(weight.node);
    auto readers = index.readers(node.output(0));
    if (node.op_type() != "MatMul" || readers.size() != 1)
      continue;
    const auto [add, product] = readers.front();
    if (add->op_type() != "Add" || add->input_size() != 2 || !index.unique_position(add->name()))
      continue;
    int slot = 1 - product;
    const auto* bias = index.constant(add->input(slot));
    const auto& matrix = *index.constant(node.input(1));
    if (bias && bias->dims_size() == 1 && bias->dims(0) == matrix.dims(1))
      biases.push_back({add->name(), slot, weight.node, matrix.dims(0), matrix.dims(1)});
  }
  return biases;
}
}  // namespace

Int8Plan plan_int8(const Model& calibration, ModelTask task) {
  // The prepared calibration graph carries shape inference for its final topology.
  const auto& graph = calibration.graph();
  const Index index(graph);
  const bool native = native_trace(calibration);
  Names weighted;
  for (const auto& n : graph.node()) {
    const auto area = native ? weight_module(n) : std::string_view(n.name());
    if (!region(area, native) || !index.unique_position(n.name()) || !eligible_weight(n, index))
      continue;
    if (n.op_type() == "Conv" && ((index.constant(n.input(1))->dims(1) % kInt8ChannelAlignment) *
                                  (integer(n, "group", 1) % kInt8ChannelAlignment)) %
                                     kInt8ChannelAlignment)
      continue;
    weighted.insert(n.name());
  }
  auto blocks = attention_blocks(graph, index, native);
  std::vector<bool> fused(blocks.size(), true);
  bool changed;
  do {
    changed = false;
    for (std::size_t i = 0; i < blocks.size(); ++i) {
      if (!fused[i])
        continue;
      const auto& b = blocks[i];
      if (b.eligible && subset(b.projected, weighted) && subset(b.reaching, weighted))
        continue;
      if (!b.output)
        throw std::invalid_argument("missing output projection of floating attention: " +
                                    b.scores->name());
      for (const auto& key : b.projected)
        weighted.erase(key);
      fused[i] = false;
      changed = true;
    }
  } while (changed);
  std::unordered_map<std::string, Names> successors;
  for (const auto& n : graph.node())
    if (weighted.contains(n.name())) {
      if (float_pe_mlp(native ? weight_module(n) : std::string_view(n.name()), native))
        weighted.erase(n.name());
      else
        successors.emplace(n.name(), gelu_successors(n, index));
    }
  do {
    auto count = weighted.size();
    std::erase_if(weighted, [&](const auto& key) { return !subset(successors.at(key), weighted); });
    changed = count != weighted.size();
  } while (changed);
  Names matmuls;
  for (std::size_t i = 0; i < blocks.size(); ++i) {
    const auto& b = blocks[i];
    if (fused[i]) {
      if (!subset(b.projected, weighted) || !subset(b.reaching, weighted))
        throw std::invalid_argument("inconsistent projected INT8 attention: " + b.scores->name());
      matmuls.insert(b.scores->name());
      matmuls.insert(b.context->name());
    } else if (std::ranges::any_of(b.reaching,
                                   [&](const auto& key) { return weighted.contains(key); }))
      throw std::invalid_argument("INT8 projection reaches floating attention: " +
                                  b.scores->name());
  }
  if (weighted.empty())
    throw std::invalid_argument("no eligible RF-DETR backbone encoder or decoder weight");
  Int8Plan plan;
  std::unordered_set<const Tensor*> verified;
  for (const auto& n : graph.node()) {
    if (weighted.contains(n.name())) {
      const auto* t = index.constant(n.input(1));
      if (verified.insert(t).second)
        verify_finite(*t, n.name());
      plan.weights_.push_back(
          {n.name(), n.input(1),
           n.op_type() == "Conv" || (n.op_type() == "Gemm" && integer(n, "transB", 0)) ? 0 : 1});
      plan.slots_.push_back({n.name(), 0, n.input(0)});
    } else if (matmuls.contains(n.name()))
      for (int i : {0, 1})
        plan.slots_.push_back({n.name(), i, n.input(i)});
  }
  if (task == ModelTask::Detection) {
    plan.smoothing_ = smoothing_norms(graph, index, native, weighted);
    plan.biases_ = bias_targets(index, native, plan.weighted(), successors);
  }
  return plan;
}
}  // namespace mmltk::backend::models::rfdetr::precision
