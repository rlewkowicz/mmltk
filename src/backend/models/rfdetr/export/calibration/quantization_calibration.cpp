// RF-DETR TensorRT deployment algorithm. Copyright (c) 2025 Roboflow. Apache-2.0, see NOTICE.
/// Selects the project's ONNX protobuf namespace for calibration graph edits.
#define ONNX_NAMESPACE mmltk_onnx
#include "quantization_calibration.h"
#include "calibration_reader.h"
#include "graph/onnx_graph.h"
#include "precision/precision_graph_io.h"
#include "quantization_probe.h"
#include "precision/quantization_plan.h"
#include "precision/precision_graph.h"
#include <onnx/checker.h>
#include <google/protobuf/repeated_ptr_field.h>
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <ranges>
#include <span>
#include <stdfloat>
#include <stdexcept>
#include <utility>

namespace mmltk::backend::models::rfdetr::precision {
namespace {
/// Binary16 storage used for deployment scales and rounded weights.
using Half = std::float16_t;
/// Largest finite magnitude representable by a binary16 value.
constexpr double half_max = 65504.0;
/// Smallest normal half-precision scale permitted for quantization.
constexpr double minimum_step = 0x1p-14;

/// Divides a finite nonnegative peak by 127, floors the step at the smallest normal FP16 value and
/// rejects overflow.
Half activation_step(double maximum) {
  if (!std::isfinite(maximum) || maximum < 0 || maximum / 127 > half_max)
    throw std::invalid_argument("calibration activation range cannot fit a finite FP16 scale");
  return static_cast<Half>(std::max(maximum / 127, minimum_step));
}

/// Pairs packed signed weight bytes with per-channel FP16 scales.
struct PackedWeight {
  /// Signed quantized values in the original tensor order.
  std::string values;
  /// One positive step for each channel along the quantization axis.
  std::vector<Half> scales;
};

/// Rounds scaled FP16 weights to nearest even from minus 127 through 127, rejecting invalid axes
/// and nonfinite values.
PackedWeight quantize_weight(const Tensor& tensor, int axis) {
  if (axis < 0 || axis >= tensor.dims_size() || tensor.dims(axis) <= 0)
    throw std::invalid_argument("invalid quantized weight axis: " + tensor.name());
  const FloatingElements data(tensor);
  const auto channels = static_cast<std::size_t>(tensor.dims(axis));
  if (!data.size())
    throw std::invalid_argument("empty quantized weight: " + tensor.name());
  std::size_t inner = 1;
  for (auto d = axis + 1; d < tensor.dims_size(); ++d)
    inner *= tensor.dims(d);
  std::vector<float> maxima(channels);
  // The bias probe casts the smoothed FP32 weight to half before measuring it.
  // Emission reads the independently smoothed half tensor via the same path.
  const auto value = [&](std::size_t i) {
    return static_cast<float>(static_cast<Half>(data[i]));
  };
  const auto channel = [&](std::size_t i) {
    return i / inner % channels;
  };
  for (std::size_t i = 0; i < data.size(); ++i) {
    const float v = value(i);
    if (!std::isfinite(v))
      throw std::invalid_argument("nonfinite quantized weight: " + tensor.name());
    auto& peak = maxima[channel(i)];
    peak = std::max(peak, std::abs(v));
  }
  PackedWeight result;
  for (float m : maxima)
    result.scales.push_back(
        static_cast<Half>(std::max(m / 127.F, static_cast<float>(minimum_step))));
  result.values.resize(data.size());
  for (std::size_t i = 0; i < data.size(); ++i) {
    const float quotient = value(i) / static_cast<float>(result.scales[channel(i)]);
    // std::round uses ties away from zero; the reference rounds ties to even.
    const int lower = static_cast<int>(std::floor(quotient));
    const float fraction = quotient - static_cast<float>(lower);
    const int rounded = lower + (fraction > 0.5F || (fraction == 0.5F && lower % 2 != 0));
    result.values[i] =
        std::bit_cast<char>(static_cast<std::int8_t>(std::clamp(rounded, -127, 127)));
  }
  return result;
}

/// Appends uniquely named calibration constants and operations to a borrowed graph.
class Builder {
public:
  /// Seeds collision tracking with existing tensors and node names.
  explicit Builder(Graph& graph) : g(graph), names_(tensor_names(g)) {
    for (const auto& node : g.node())
      names_.insert(node.name());
  }

  /// Reserves a distinct graph identifier derived from a proposed stem.
  std::string name(std::string stem) { return unique_name(std::move(stem), names_); }

  /// Appends typed raw tensor data with the supplied shape and returns its allocated name.
  template <class T>
  std::string initializer(std::string stem, int type, std::span<const T> values,
                          std::span<const std::int64_t> shape) {
    auto* tensor = g.add_initializer();
    tensor->set_name(name(std::move(stem)));
    tensor->set_data_type(type);
    for (auto d : shape)
      tensor->add_dims(d);
    tensor->set_raw_data(values.data(), values.size_bytes());
    return tensor->name();
  }

  /// Creates a rank-zero initializer from one typed value.
  template <class T>
  std::string scalar(std::string stem, int type, T value) {
    return initializer(std::move(stem), type, std::span<const T>(&value, 1), {});
  }

  /// Appends a vector of integer dimensions for a probe operation.
  std::string dims(std::string stem, std::initializer_list<std::int64_t> values) {
    return append_integers(g, name(std::move(stem)), {values.begin(), values.size()}).name();
  }

  /// Creates a single-output operation and returns its output identifier.
  std::string node(const char* type, const std::string& stem,
                   std::initializer_list<std::string> inputs) {
    auto output = name(stem);
    append_op(*g.mutable_node(), type, name(output + "_node"), inputs, output);
    return output;
  }

  /// Builds an activation quantize/dequantize pair for direct emission or deferred insertion.
  std::string activation_qdq(const std::string& input, const std::string& scale,
                             const std::string& zero, std::string q_stem, std::string dq_stem,
                             std::vector<Node>* before = nullptr) {
    auto q = name(std::move(q_stem));
    auto dq = name(std::move(dq_stem));
    const auto next = [&]() -> Node& {
      return before ? before->emplace_back() : *g.add_node();
    };
    populate_op(next(), "QuantizeLinear", name(q + (before ? "_Q" : "_node")), {input, scale, zero},
                q);
    populate_op(next(), "DequantizeLinear", name(dq + (before ? "_DQ" : "_node")), {q, scale, zero},
                dq);
    return dq;
  }

  /// Adds a reduction that removes the reduced dimensions.
  std::string reduction(const char* type, const std::string& stem,
                        std::initializer_list<std::string> inputs) {
    auto out = node(type, stem, inputs);
    integer_attribute(*g.mutable_node(g.node_size() - 1), "keepdims", 0);
    return out;
  }

  /// Maps NaNs to the supplied infinity before taking peak absolute activation values.
  std::string guarded(const std::string& x, const std::string& inf) {
    const auto abs = node("Abs", x + "__abs", {x}), nan = node("IsNaN", x + "__isnan", {x});
    return node("Where", x + "__guarded", {nan, inf, abs});
  }

  /// Graph receiving new constants and measurement nodes.
  Graph& g;

private:
  /// Names already present or reserved by this builder.
  Names names_;
};

/// Binds an MLP bias correction target to its projected input and constant matrix.
struct BiasOperands {
  /// Borrowed bias addition and projection geometry from the structural plan.
  const MlpBias& target;
  /// Name of the activation feeding the projection.
  const std::string& activation;
  /// Constant matrix used to estimate quantization error by output channel.
  const Tensor& weight;
};

/// Pairs channel means before and after simulated activation quantization.
struct ChannelMeans {
  /// Means of the original activation channels.
  std::vector<double> plain;
  /// Means after quantization and dequantization.
  std::vector<double> rounded;
};

/// Shares one calibration reader, CUDA execution context and cancellation policy across
/// measurements.
struct Probes {
  /// Source of the same admitted samples for each pass.
  CalibrationReader& reader;
  /// CUDA device selected for probe sessions.
  int device;
  /// Borrowed stream kept valid through probe retirement.
  cudaStream_t stream;
  /// Optional pass-aware progress callback.
  const CalibrationProgress& progress;
  /// Stop request observed between graph edits and during probe execution.
  std::stop_token stop;

  /// Runs a measurement graph and reports progress in real images against the reader size.
  void submit(Model probe, const std::vector<ProbeOutput>& outputs, CalibrationPass pass) const {
    run_calibration_probe(std::move(probe), outputs, reader, device, stream, stop,
                          [&](std::size_t images) {
                            if (progress)
                              progress(pass, images, reader.size());
                          });
  }

  /// Collects channel peaks for smoothing or tensor peaks for activation ranges.
  void maxima(const Model& model, auto&& values, CalibrationPass pass) const {
    if (values.empty())
      return;
    Model probe = model;
    Builder build(*probe.mutable_graph());
    const auto inf =
        build.scalar("probe_inf", Tensor::FLOAT, std::numeric_limits<float>::infinity());
    const bool by_channel = pass == CalibrationPass::Smoothing;
    const auto axis = by_channel ? build.dims("probe_rows_axis", {0}) : std::string{};
    std::vector<ProbeOutput> outputs;
    outputs.reserve(values.size());
    for (auto&& [input, maxima] : values) {
      auto x = input;
      const auto width = std::ssize(maxima);
      if (by_channel) {
        const auto dims = build.dims(input + "__rows_shape", {-1, width});
        x = build.node("Reshape", input + "__rows", {input, dims});
      }
      const auto guarded = build.guarded(x, inf);
      if (by_channel)
        outputs.push_back({build.reduction("ReduceMax", input + "__channel_max", {guarded, axis}),
                           {width},
                           input,
                           ProbeReduction::Maximum,
                           maxima});
      else
        outputs.push_back({build.reduction("ReduceMax", input + "__absmax", {guarded}),
                           {},
                           input,
                           ProbeReduction::Maximum,
                           maxima});
    }
    submit(std::move(probe), outputs, pass);
  }

  /// Measures original and rounded means for the activations used by bias targets.
  std::map<std::string, ChannelMeans> means(const Model& model,
                                            std::span<const BiasOperands> biases,
                                            const std::map<std::string, double>& ranges) const {
    Model probe = model;
    Builder build(*probe.mutable_graph());
    const auto axis = build.dims("probe_means_axis", {1});
    const auto zero = build.scalar("probe_zero", Tensor::INT8, std::int8_t{0});
    const auto batch = reader.input().graph_batch;
    std::vector<ProbeOutput> outputs;
    std::map<std::string, ChannelMeans> sums;
    for (const auto& operands : biases) {
      const auto& x = operands.activation;
      const auto channels = operands.weight.dims(0);
      const auto [it, inserted] = sums.try_emplace(x);
      auto& [plain, rounded] = it->second;
      if (!inserted) {
        if (channels != std::ssize(plain))
          throw std::invalid_argument("inconsistent bias measurement channels: " + x);
        continue;
      }
      plain.resize(channels);
      rounded.resize(channels);
      const auto shape = build.dims(x + "__shape", {batch, -1, channels});
      const auto step = build.scalar(x + "__step", Tensor::FLOAT,
                                     static_cast<float>(activation_step(ranges.at(x))));
      const auto rows = build.node("Reshape", x + "__rows", {x, shape});
      const auto dq = build.activation_qdq(rows, step, zero, x + "__int8", x + "__dequantized");
      outputs.push_back({build.reduction("ReduceMean", rows + "__mean", {rows, axis}),
                         {batch, channels},
                         x,
                         ProbeReduction::PerImageMean,
                         plain});
      outputs.push_back({build.reduction("ReduceMean", dq + "__mean", {dq, axis}),
                         {batch, channels},
                         x,
                         ProbeReduction::PerImageMean,
                         rounded});
    }
    submit(std::move(probe), outputs, CalibrationPass::Biases);
    for (const auto& output : outputs)
      for (double& value : output.accumulator)
        value /= static_cast<double>(reader.size());
    return sums;
  }
};

/// Visits normalization parameters and associated projection weights with their channel layout.
template <class F>
void visit_norm_terms(const Index& index, const SmoothingNorm& norm, const F& fn) {
  const auto& n = index.require_operation(norm.node);
  if (n.op_type() != "LayerNormalization" || n.input_size() != 3 || n.output_size() < 1)
    throw std::invalid_argument("missing smoothing LayerNormalization: " + norm.node);
  const auto& output = n.output(0);
  const auto readers = index.readers(output);
  if (readers.size() != norm.readers.size())
    throw std::invalid_argument("smoothing readers changed: " + norm.node);
  for (int slot : {1, 2}) {
    const auto* value = index.constant(n.input(slot));
    if (!value || value->dims_size() != 1 || value->dims(0) != norm.channels)
      throw std::invalid_argument("missing smoothing parameter: " + norm.node);
    fn(n, slot, *value, std::size_t{1}, false);
  }
  for (const auto& [name, columns] : norm.readers) {
    const auto& reader = index.require_operation(name);
    if (reader.op_type() != "MatMul" || reader.input_size() != 2 || reader.input(0) != output)
      throw std::invalid_argument("missing smoothing projection: " + name);
    const auto* w = index.constant(reader.input(1));
    if (!w || w->dims_size() != 2 || w->dims(0) != norm.channels || w->dims(1) != columns)
      throw std::invalid_argument("invalid smoothing weights: " + name);
    fn(reader, 1, *w, std::size_t(w->dims(1)), true);
  }
}

/// Balances activation and weight peaks per channel and skips transformations that cannot fit FP16.
ChannelStatistics smoothing_scales(const Model& model, std::span<const SmoothingNorm> norms,
                                   const Probes& probes) {
  if (norms.empty())
    return {};
  const Index index(model.graph());
  ChannelStatistics maxima, result;
  maxima.reserve(norms.size());
  for (const auto& n : norms)
    maxima.emplace_back(n.output, std::vector<double>(n.channels));
  probes.maxima(model, maxima, CalibrationPass::Smoothing);
  for (const auto& [n, peak] : std::views::zip(norms, maxima)) {
    check_calibration_stop(probes.stop);
    auto& scales = peak.second;
    std::vector<double> weights(n.channels);
    visit_norm_terms(index, n,
                     [&](const Node&, int, const Tensor& t, std::size_t width, bool projection) {
                       if (!projection)
                         return;
                       FloatingElements values(t);
                       for (std::size_t i = 0; i < values.size(); ++i) {
                         auto& w = weights[i / width];
                         const double x = std::abs(values[i]);
                         w = std::isfinite(x) ? std::max(w, x) : x;
                       }
                     });
    double logs = 0;
    for (std::size_t c = 0; c < scales.size(); ++c) {
      scales[c] =
          scales[c] > 0 && weights[c] > 0 ? std::sqrt(scales[c]) / std::sqrt(weights[c]) : 1;
      logs += std::log(scales[c]);
    }
    const double mean = std::exp(logs / static_cast<double>(n.channels));
    for (auto& s : scales)
      s /= mean;
    bool fits = true;
    visit_norm_terms(
        index, n, [&](const Node&, int, const Tensor& t, std::size_t width, bool projection) {
          FloatingElements values(t);
          for (std::size_t i = 0; fits && i < values.size(); ++i) {
            const double x = projection ? values[i] * scales[i / width] : values[i] / scales[i];
            fits = std::abs(x) < half_max;
          }
        });
    if (fits)
      result.emplace_back(n.node, std::move(scales));
  }
  return result;
}

/// Stages transformed constants against a stable index before rewiring graph inputs.
class Replacements {
public:
  /// Indexes original consumers and reserves existing tensor names.
  explicit Replacements(Graph& graph) : graph_(graph), index(graph), names_(tensor_names(graph)) {}

  /// Transforms a floating initializer into a separate same-shaped tensor for one input slot.
  template <class F>
  void replace(const Node& node, int slot, const Tensor& old, const char* suffix,
               const F& transform) {
    const FloatingElements values(old);
    Tensor tensor;
    tensor.set_name(unique_name(node.input(slot) + suffix, names_));
    tensor.set_data_type(old.data_type());
    tensor.mutable_dims()->CopyFrom(old.dims());
    auto* raw = tensor.mutable_raw_data();
    raw->resize(values.width() * values.size());
    for (std::size_t i = 0; i < values.size(); ++i) {
      double v = transform(double(values[i]), i);
      auto* destination = raw->data() + values.width() * i;
      if (old.data_type() == Tensor::FLOAT) {
        const float x = static_cast<float>(v);
        std::memcpy(destination, &x, sizeof(x));
      } else {
        const Half x = static_cast<Half>(v);
        std::memcpy(destination, &x, sizeof(x));
      }
    }
    replaced_.insert(node.input(slot));
    swaps_.push_back({*index.unique_position(node.name()), slot, std::move(tensor)});
  }

  /// Installs queued constants, rebinds their consumers and drops originals that became unread.
  void finish() {
    for (auto& [pos, slot, tensor] : swaps_) {
      graph_.mutable_node(pos)->set_input(slot, tensor.name());
      graph_.add_initializer()->Swap(&tensor);
    }
    drop_unread_initializers(graph_, std::move(replaced_));
  }

private:
  /// Graph whose initializers are replaced when staging finishes.
  Graph& graph_;

public:
  /// Original graph lookup retained throughout transformation planning.
  Index index;

private:
  /// Tensor identifiers reserved for existing and new constants.
  Names names_;
  /// Original names eligible for removal after consumer rewiring.
  Names replaced_;

  /// One deferred assignment of a new constant to a node input.
  struct Swap {
    /// Position of the consumer in the original graph.
    int pos;
    /// Input ordinal to rebind on that consumer.
    int slot;
    /// Transformed tensor to install during finalization.
    Tensor value;
  };

  /// Ordered input changes accumulated before graph mutation.
  std::vector<Swap> swaps_;
};

/// Applies reciprocal channel scaling to normalization and projection parameters.
void apply_smoothing(Model& model, std::span<const SmoothingNorm> norms,
                     const ChannelStatistics& scales, std::stop_token stop) {
  if (scales.empty())
    return;
  Replacements edit(*model.mutable_graph());
  auto measured = scales.begin();
  for (const auto& n : norms) {
    if (measured == scales.end())
      break;
    if (measured->first != n.node)
      continue;  // The FP32 fit check can skip a planned norm.
    check_calibration_stop(stop);
    const auto& s = measured->second;
    visit_norm_terms(
        edit.index, n,
        [&](const Node& node, int slot, const Tensor& t, std::size_t width, bool projection) {
          edit.replace(node, slot, t, "_smoothed", [&](double v, std::size_t i) {
            return projection ? v * s[i / width] : v / s[i];
          });
        });
    ++measured;
  }
  edit.finish();
}

/// Estimates rounded minus original projection means per output channel.
ChannelStatistics bias_shifts(const Model& model, const Index& index,
                              std::span<const MlpBias> biases,
                              const std::map<std::string, double>& ranges, const Probes& probes) {
  if (biases.empty())
    return {};
  std::vector<BiasOperands> operands;
  operands.reserve(biases.size());
  for (const auto& bias : biases) {
    const auto& activation = index.require_input(bias.projection, 0);
    const auto* weight = index.constant(index.require_input(bias.projection, 1));
    if (!weight || weight->dims_size() != 2 || weight->dims(0) != bias.input_channels ||
        weight->dims(1) != bias.output_channels)
      throw std::invalid_argument("missing bias measurement weight: " + bias.projection);
    operands.push_back({bias, activation, *weight});
  }
  const auto means = probes.means(model, operands, ranges);
  ChannelStatistics result;
  result.reserve(biases.size());
  for (const auto& [bias, activation, w] : operands) {
    check_calibration_stop(probes.stop);
    const FloatingElements values(w);
    const auto packed = quantize_weight(w, 1);
    const auto& [plain, rounded] = means.at(activation);
    const auto columns = packed.scales.size();
    auto& shifts = result.emplace_back(bias.add, std::vector<double>(columns)).second;
    std::vector<double> original(columns);
    for (std::size_t i = 0; i < values.size(); ++i) {
      const auto r = i / columns, c = i % columns;
      const double weight =
          double(std::bit_cast<std::int8_t>(packed.values[i])) * double(packed.scales[c]);
      shifts[c] += rounded[r] * weight;
      original[c] += plain[r] * double(values[i]);
    }
    for (std::size_t c = 0; c < columns; ++c)
      shifts[c] -= original[c];
  }
  return result;
}

/// Subtracts the estimated per-channel quantization shift from each targeted MLP bias constant.
void apply_biases(Model& model, std::span<const MlpBias> biases, const ChannelStatistics& shifts) {
  if (biases.empty())
    return;
  Replacements edit(*model.mutable_graph());
  for (const auto& [bias, measured] : std::views::zip(biases, shifts)) {
    const auto& add = edit.index.require_operation(bias.add);
    const auto& x = edit.index.require_input(bias.add, bias.slot);
    const auto& shift = measured.second;
    const auto* t = edit.index.constant(x);
    if (add.op_type() != "Add" || measured.first != bias.add || !t || t->dims_size() != 1 ||
        t->dims(0) != std::ssize(shift))
      throw std::invalid_argument("missing bias to correct: " + bias.add);
    edit.replace(add, bias.slot, *t, "_int8_corrected",
                 [&](double v, std::size_t i) { return v - shift[i]; });
  }
  edit.finish();
}

/// Places calibrated activation pairs and dequantized INT8 weights before their consumers.
void insert_qdq(Model& model, const Int8Plan& plan, const std::map<std::string, double>& ranges,
                std::stop_token stop) {
  auto& graph = *model.mutable_graph();
  const Index index(graph);
  Builder build(graph);

  /// Groups new graph operations and input rewrites at one original node.
  struct Placement {
    /// Operations emitted immediately before the selected consumer.
    std::vector<Node> before;
    /// Pairs of consumer slot indices and replacement tensor names.
    std::vector<std::pair<int, std::string>> bindings;
  };

  std::map<int, Placement> placements;
  Names replaced;
  const auto zero = build.scalar("int8_zero_point", Tensor::INT8, std::int8_t{0});
  std::map<int, std::vector<const ActivationSlot*>> ordered;
  for (const auto& s : plan.activations()) {
    (void)index.require_input(s.node, s.slot);
    ordered[*index.unique_position(s.node)].push_back(&s);
  }
  std::map<std::string, std::pair<std::string, Half>> shared;
  for (auto& [position, slots] : ordered) {
    std::ranges::sort(slots, {}, &ActivationSlot::slot);
    for (const auto* s : slots) {
      const auto& input = index.require_input(s->node, s->slot);
      const Half step = activation_step(ranges.at(s->tensor));
      auto [pair, fresh] = shared.try_emplace(input);
      auto& placement = placements[position];
      if (fresh) {
        const auto scale = build.scalar(input + "_int8_scale", Tensor::FLOAT16, step);
        pair->second = {build.activation_qdq(input, scale, zero, input + "_int8",
                                             input + "_dequantized", &placement.before),
                        step};
      } else if (pair->second.second != step)
        throw std::invalid_argument("different calibration scales resolve to one FP16 input: " +
                                    input);
      placement.bindings.emplace_back(s->slot, pair->second.first);
    }
  }
  for (const auto& weight : plan.weighted()) {
    check_calibration_stop(stop);
    const auto& input = index.require_input(weight.node, 1);
    const auto* t = index.constant(input);
    if (!t || t->data_type() != Tensor::FLOAT16)
      throw std::invalid_argument("missing FP16 deployment weight: " + weight.node);
    auto packed = quantize_weight(*t, weight.axis);
    const auto values =
        build.initializer(input + "_int8", Tensor::INT8, std::span<const char>(packed.values),
                          {t->dims().data(), std::size_t(t->dims_size())});
    const std::array dims{static_cast<std::int64_t>(packed.scales.size())};
    const auto scale = build.initializer(input + "_int8_scale", Tensor::FLOAT16,
                                         std::span<const Half>(packed.scales), dims);
    std::string zeros(packed.scales.size(), '\0');
    const auto point =
        build.initializer(values + "_zero_point", Tensor::INT8, std::span<const char>(zeros), dims);
    auto dq = build.name(values + "_dequantized");
    auto& placement = placements[*index.unique_position(weight.node)];
    auto& node = populate_op(placement.before.emplace_back(), "DequantizeLinear",
                             build.name(dq + "_DQ"), {values, scale, point}, dq);
    integer_attribute(node, "axis", weight.axis);
    placement.bindings.emplace_back(1, std::move(dq));
    replaced.insert(input);
  }
  auto* nodes = graph.mutable_node();
  google::protobuf::RepeatedPtrField<Node> merged;
  for (int position = 0; position < nodes->size(); ++position) {
    auto* node = nodes->Mutable(position);
    if (auto it = placements.find(position); it != placements.end()) {
      for (auto& before : it->second.before)
        merged.Add()->Swap(&before);
      for (auto& [slot, binding] : it->second.bindings)
        node->set_input(slot, std::move(binding));
    }
    merged.Add()->Swap(node);
  }
  nodes->Swap(&merged);
  drop_unread_initializers(graph, std::move(replaced));
}
}  // namespace

MixedGraphPlan plan_mixed_graph(const AdmittedGraph& source, std::stop_token stop) {
  check_calibration_stop(stop);
  source.require_sources_unchanged();
  auto graph = source.source();
  prepare_calibration_graph(graph, source.input());
  check_calibration_stop(stop);
  auto plan = plan_int8(graph, source.input().task);
  return {std::move(graph), std::move(plan)};
}

Model apply_mixed_calibration(const AdmittedGraph& source, const Int8Plan& plan,
                              const CalibrationStatistics& statistics, std::stop_token stop) {
  source.require_sources_unchanged();
  check_calibration_stop(stop);
  auto model = source.source();
  prepare_deployment_graph(model, source.input(), DeploymentPrecision::MixedInt8Float16);
  apply_smoothing(model, plan.smoothing(), statistics.smoothing, stop);
  apply_biases(model, plan.biases(), statistics.bias_shifts);
  insert_qdq(model, plan, statistics.ranges, stop);
  preserve_attention_accumulation(model);
  mmltk_onnx::checker::check_model(model);
  check_calibration_stop(stop);
  infer_shapes(model);
  verify_prepared_graph(source, model);
  check_calibration_stop(stop);
  source.require_sources_unchanged();
  return model;
}

MixedGraph prepare_mixed_graph(const AdmittedGraph& source, MixedGraphPlan working,
                               CalibrationReader& reader, int device, cudaStream_t stream,
                               std::stop_token stop, const CalibrationProgress& progress) {
  const auto& admitted = source.input();
  const auto& selection = reader.input();
  if (admitted.task != selection.task || admitted.graph_batch != selection.graph_batch ||
      admitted.width != selection.width || admitted.height != selection.height ||
      admitted.channels != selection.channels || !admitted.calibration || !selection.calibration ||
      admitted.calibration->source != selection.calibration->source ||
      (admitted.calibration->source == CalibrationSource::CompiledDataset &&
       admitted.calibration->source_transfer != selection.calibration->source_transfer) ||
      admitted.calibration->image_limit != selection.calibration->image_limit ||
      std::filesystem::absolute(admitted.calibration->path) != selection.calibration->path)
    throw std::invalid_argument("calibration reader differs from the admitted deployment input");
  source.require_sources_unchanged();
  check_calibration_stop(stop);
  MixedGraph result;
  auto plan = [&] {
    auto calibration = std::move(working.calibration);
    auto planned = std::move(working.plan);
    Probes probes{reader, device, stream, progress, stop};
    result.statistics.smoothing = smoothing_scales(calibration, planned.smoothing(), probes);
    apply_smoothing(calibration, planned.smoothing(), result.statistics.smoothing, stop);
    const Index index(calibration.graph());
    auto& ranges = result.statistics.ranges;
    for (const auto& s : planned.activations()) {
      if (index.require_input(s.node, s.slot) != s.tensor)
        throw std::invalid_argument("calibration activation identity changed: " + s.node);
      ranges.try_emplace(s.tensor, 0.);
    }
    auto scalars = ranges | std::views::transform([](auto& entry) {
                     return std::pair<const std::string&, std::span<double>>(
                         entry.first, std::span(&entry.second, 1));
                   });
    probes.maxima(calibration, scalars, CalibrationPass::Ranges);
    for (const auto& [name, value] : ranges)
      (void)activation_step(value);
    result.statistics.bias_shifts =
        bias_shifts(calibration, index, planned.biases(), ranges, probes);
    return planned;
  }();
  check_calibration_stop(stop);
  result.model = apply_mixed_calibration(source, plan, result.statistics, stop);
  reader.require_sources_unchanged(stop);
  reader.require_live_admission(stop);
  source.require_sources_unchanged();
  return result;
}
}  // namespace mmltk::backend::models::rfdetr::precision
