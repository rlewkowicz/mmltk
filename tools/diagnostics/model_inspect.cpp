// Read-only model inventory. Built by --diagnose-gpu-program --torch --onnx;
// it does not deserialize or execute Python checkpoint objects or model code.
#include <onnx/onnx_pb.h>
#include <ATen/ATen.h>
#include <ATen/Parallel.h>
#include <caffe2/serialize/inline_container.h>
#include <torch/serialize/input-archive.h>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {
/// Access ONNX model schema types through the configured library namespace.
namespace onnx = ONNX_NAMESPACE;
/// Retain insertion order when presenting model inspection evidence.
using Json = nlohmann::ordered_json;
/// Bound recursive graph and checkpoint inspection to 32 nested levels.
constexpr std::size_t kMaximumDepth = 32;
/// Limit traversal of model output dependencies to 128 visited nodes.
constexpr std::size_t kMaximumHeadNodes = 128;

/// Select mounted artifacts and optional inspection detail.
struct Options {
  /// Visit models and weight archives in the requested order.
  std::vector<std::filesystem::path> paths;
  /// Accept names containing any of these fragments.
  std::vector<std::string> matches;
  /// Include individual graph operation descriptions in the output.
  bool nodes = false;
  /// Request per-channel tensor statistics where supported.
  bool channels = false;
};

/// Accept every name when no filter fragments were supplied.
bool matches(const Options& options, std::string_view name) {
  return options.matches.empty() || std::ranges::any_of(options.matches, [&](const auto& part) {
           return name.find(part) != std::string_view::npos;
         });
}

/// Flatten a tensor into a contiguous sequence of double-precision values.
Json vector_values(const at::Tensor& input) {
  const auto values = input.to(at::kDouble).contiguous().reshape({-1});
  const auto* data = values.const_data_ptr<double>();
  return std::vector<double>(data, data + values.numel());
}

/// Describe tensor shape, dtype and optional channel measurements.
Json tensor_info(const at::Tensor& tensor, bool channels) {
  Json result{{"dtype", c10::toString(tensor.scalar_type())},
              {"shape", tensor.sizes().vec()},
              {"elements", tensor.numel()},
              {"bytes", tensor.nbytes()}};
  if (!tensor.numel() || (!tensor.is_floating_point() && tensor.scalar_type() != at::kChar))
    return result;
  const auto values = tensor.to(at::kDouble);
  const auto finite = at::isfinite(values);
  result["nonfinite"] = values.numel() - finite.sum().item<std::int64_t>();
  if (result["nonfinite"] != 0)
    return result;
  result["min"] = values.min().item<double>();
  result["max"] = values.max().item<double>();
  result["mean"] = values.mean().item<double>();
  result["zeros"] = values.eq(0).sum().item<std::int64_t>();
  if (channels && tensor.dim() > 0 && tensor.dim() <= 4) {
    // Report axis-indexed ranges without guessing the output-channel axis from
    // a file name; MatMul/Gemm transposition remains visible in the graph report.
    result["axis_absmax"] = Json::array();
    for (std::int64_t axis = 0; axis < std::min<std::int64_t>(tensor.dim(), 2); ++axis) {
      std::vector<std::int64_t> dimensions;
      for (std::int64_t i = 0; i < tensor.dim(); ++i)
        if (i != axis)
          dimensions.push_back(i);
      const auto maximum = dimensions.empty() ? values.abs() : values.abs().amax(dimensions);
      result["axis_absmax"].push_back({{"axis", axis}, {"values", vector_values(maximum)}});
    }
  }
  return result;
}

/// Map an ONNX element type to its native tensor representation.
at::ScalarType tensor_type(int type) {
  switch (type) {
    case onnx::TensorProto::FLOAT:
      return at::kFloat;
    case onnx::TensorProto::DOUBLE:
      return at::kDouble;
    case onnx::TensorProto::FLOAT16:
      return at::kHalf;
    case onnx::TensorProto::BFLOAT16:
      return at::kBFloat16;
    case onnx::TensorProto::INT8:
      return at::kChar;
    case onnx::TensorProto::UINT8:
      return at::kByte;
    case onnx::TensorProto::INT32:
      return at::kInt;
    case onnx::TensorProto::INT64:
      return at::kLong;
    case onnx::TensorProto::BOOL:
      return at::kBool;
    default:
      throw std::invalid_argument("tensor statistics do not support this ONNX element type");
  }
}

/// Validate tensor dimensions and backing data before allocating inline storage.
std::size_t inline_tensor_bytes(const onnx::TensorProto& value, at::ScalarType type) {
  std::size_t elements = 1;
  for (const auto dimension : value.dims()) {
    if (dimension < 0 ||
        (dimension &&
         elements > static_cast<std::size_t>(std::numeric_limits<std::int64_t>::max() / dimension)))
      throw std::invalid_argument("invalid ONNX tensor shape");
    elements *= static_cast<std::size_t>(dimension);
  }
  const auto width = c10::elementSize(type);
  if (elements > std::numeric_limits<std::size_t>::max() / width)
    throw std::invalid_argument("ONNX tensor byte size overflows");
  const auto bytes = elements * width;
  if (!value.raw_data().empty()) {
    if (value.raw_data().size() != bytes)
      throw std::invalid_argument("ONNX raw tensor size mismatch");
  } else {
    int count = value.int32_data_size();
    if (type == at::kFloat)
      count = value.float_data_size();
    else if (type == at::kDouble)
      count = value.double_data_size();
    else if (type == at::kLong)
      count = value.int64_data_size();
    if (static_cast<std::size_t>(count) != elements)
      throw std::invalid_argument("ONNX typed tensor size mismatch");
  }
  return bytes;
}

/// Copy validated inline ONNX values into an owned CPU tensor.
at::Tensor tensor_value(const onnx::TensorProto& value, at::ScalarType type) {
  const std::vector<std::int64_t> shape(value.dims().begin(), value.dims().end());
  auto tensor = at::empty(shape, at::TensorOptions().device(at::kCPU).dtype(type));
  if (!tensor.numel())
    return tensor;
  if (!value.raw_data().empty()) {
    std::memcpy(tensor.data_ptr(), value.raw_data().data(), tensor.nbytes());
    return tensor;
  }
  const auto copy = [&](const auto& elements) {
    std::memcpy(tensor.data_ptr(), elements.data(), tensor.nbytes());
  };
  switch (value.data_type()) {
    case onnx::TensorProto::FLOAT:
      copy(value.float_data());
      break;
    case onnx::TensorProto::DOUBLE:
      copy(value.double_data());
      break;
    case onnx::TensorProto::INT64:
      copy(value.int64_data());
      break;
    case onnx::TensorProto::INT32:
      copy(value.int32_data());
      break;
    default:
      for (std::int64_t i = 0; i < tensor.numel(); ++i) {
        const auto bits = static_cast<std::uint32_t>(value.int32_data(static_cast<int>(i)));
        if (tensor.element_size() == 2)
          static_cast<std::uint16_t*>(tensor.data_ptr())[i] = static_cast<std::uint16_t>(bits);
        else
          static_cast<std::uint8_t*>(tensor.data_ptr())[i] = static_cast<std::uint8_t>(bits);
      }
  }
  return tensor;
}

/// Describe an ONNX value’s declared name, shape and element type.
Json value_info(const onnx::ValueInfoProto& value) {
  Json result{{"name", value.name()}};
  if (value.type().has_tensor_type()) {
    const auto& type = value.type().tensor_type();
    result["dtype"] = onnx::TensorProto_DataType_Name(type.elem_type());
    result["shape"] = Json::array();
    for (const auto& dimension : type.shape().dim()) {
      if (dimension.has_dim_value())
        result["shape"].push_back(dimension.dim_value());
      else
        result["shape"].push_back(dimension.dim_param());
    }
  }
  return result;
}

/// Expose a graph operation with its inputs and outputs.
Json node_info(const onnx::NodeProto& node) {
  Json result{{"name", node.name()},
              {"domain", node.domain()},
              {"op", node.op_type()},
              {"inputs", std::vector<std::string>(node.input().begin(), node.input().end())},
              {"outputs", std::vector<std::string>(node.output().begin(), node.output().end())}};
  for (const auto& attribute : node.attribute()) {
    if (attribute.type() == onnx::AttributeProto::INT)
      result["attributes"][attribute.name()] = attribute.i();
    else if (attribute.type() == onnx::AttributeProto::FLOAT)
      result["attributes"][attribute.name()] = attribute.f();
    else if (attribute.type() == onnx::AttributeProto::INTS)
      result["attributes"][attribute.name()] =
          std::vector<std::int64_t>(attribute.ints().begin(), attribute.ints().end());
  }
  return result;
}

/// Summarize the operations present in an ONNX graph.
void graph_counts(const onnx::GraphProto& graph, std::map<std::string, std::uint64_t>& ops,
                  std::size_t depth = 0) {
  if (depth > kMaximumDepth)
    throw std::invalid_argument("ONNX graph nesting exceeds inspection limit");
  for (const auto& node : graph.node()) {
    ++ops[node.domain().empty() ? node.op_type() : node.domain() + "::" + node.op_type()];
    for (const auto& attribute : node.attribute()) {
      if (attribute.has_g())
        graph_counts(attribute.g(), ops, depth + 1);
      for (const auto& child : attribute.graphs())
        graph_counts(child, ops, depth + 1);
    }
  }
}

/// Traverse nested graph attributes to inventory tensor values and types.
void tensor_inventory(const onnx::GraphProto& graph, const Options& options, Json& result,
                      std::string_view scope = {}, std::size_t depth = 0) {
  if (depth > kMaximumDepth)
    throw std::invalid_argument("ONNX graph nesting exceeds inspection limit");
  std::unordered_map<std::string, std::vector<const onnx::NodeProto*>> consumers;
  for (const auto& node : graph.node())
    for (const auto& input : node.input())
      consumers[input].push_back(&node);
  const auto publish = [&](Json entry, const std::string& graph_value, bool selected) {
    auto& count = result["tensor_dtypes"][entry.at("dtype").get<std::string>()];
    count = count.is_null() ? 1 : count.get<std::uint64_t>() + 1;
    if (entry.contains("statistics_unavailable"))
      result["unavailable_tensors"].push_back(entry);
    if (selected) {
      if (const auto it = consumers.find(graph_value); it != consumers.end())
        for (const auto* consumer : it->second)
          entry["consumers"].push_back(node_info(*consumer));
      result["tensors"].push_back(std::move(entry));
    }
  };
  const auto external = [](const onnx::TensorProto& value) {
    return value.data_location() == onnx::TensorProto::EXTERNAL || value.external_data_size() != 0;
  };
  const auto append = [&](const onnx::TensorProto& value, const std::string& name,
                          std::string_view storage, const std::string& graph_value) {
    const auto dtype = onnx::TensorProto_DataType_Name(value.data_type());
    Json entry{{"name", name},
               {"storage", storage},
               {"dtype", dtype},
               {"shape", std::vector<std::int64_t>(value.dims().begin(), value.dims().end())}};
    const bool selected = matches(options, name);
    if (external(value))
      entry["statistics_unavailable"] = "external tensor data";
    else if (value.has_segment())
      entry["statistics_unavailable"] = "segmented tensor storage";
    else {
      try {
        const auto type = tensor_type(value.data_type());
        const auto length = inline_tensor_bytes(value, type);
        auto& bytes = result["inline_tensor_bytes"][dtype];
        bytes = (bytes.is_null() ? 0 : bytes.get<std::uint64_t>()) + length;
        if (selected)
          entry["statistics"] = tensor_info(tensor_value(value, type), options.channels);
      } catch (const std::invalid_argument& error) {
        entry["statistics_unavailable"] = error.what();
      }
    }
    publish(std::move(entry), graph_value, selected);
  };
  const auto append_sparse = [&](const onnx::SparseTensorProto& value, const std::string& name,
                                 std::string_view storage, const std::string& graph_value) {
    Json entry{{"name", name},
               {"storage", storage},
               {"dtype", onnx::TensorProto_DataType_Name(value.values().data_type())},
               {"shape", std::vector<std::int64_t>(value.dims().begin(), value.dims().end())},
               {"statistics_unavailable", "sparse tensor storage"},
               {"values_external", external(value.values())},
               {"indices_external", external(value.indices())}};
    publish(std::move(entry), graph_value, matches(options, name));
  };
  for (const auto& value : graph.initializer())
    append(value, std::string(scope) + value.name(), "initializer", value.name());
  for (const auto& value : graph.sparse_initializer())
    append_sparse(value, std::string(scope) + value.values().name(), "sparse_initializer",
                  value.values().name());
  for (int i = 0; i < graph.node_size(); ++i) {
    const auto& node = graph.node(i);
    const auto name = std::string(scope) +
                      (node.output_size() ? node.output(0) : "node[" + std::to_string(i) + ']');
    for (const auto& attribute : node.attribute()) {
      const auto attribute_name = name + '/' + attribute.name();
      if (attribute.has_t())
        append(attribute.t(), name, "tensor_attribute", node.output_size() ? node.output(0) : "");
      for (int j = 0; j < attribute.tensors_size(); ++j)
        append(attribute.tensors(j), attribute_name + '[' + std::to_string(j) + ']',
               "tensor_list_attribute", "");
      if (attribute.has_sparse_tensor())
        append_sparse(attribute.sparse_tensor(), attribute_name, "sparse_tensor_attribute",
                      node.output_size() ? node.output(0) : "");
      for (int j = 0; j < attribute.sparse_tensors_size(); ++j)
        append_sparse(attribute.sparse_tensors(j), attribute_name + '[' + std::to_string(j) + ']',
                      "sparse_tensor_list_attribute", "");
      if (attribute.has_g())
        tensor_inventory(attribute.g(), options, result, attribute_name + '/', depth + 1);
      for (int j = 0; j < attribute.graphs_size(); ++j)
        tensor_inventory(attribute.graphs(j), options, result,
                         attribute_name + '[' + std::to_string(j) + "]/", depth + 1);
    }
  }
}

/// Read an ONNX model and report graph, tensor and output dependencies.
Json inspect_onnx(const std::filesystem::path& path, const Options& options) {
  onnx::ModelProto model;
  std::ifstream input(path, std::ios::binary);
  if (!input || !model.ParseFromIstream(&input))
    throw std::runtime_error("cannot parse ONNX model: " + path.string());
  const auto& graph = model.graph();
  Json result{{"format", "ONNX"},
              {"ir_version", model.ir_version()},
              {"producer", model.producer_name()},
              {"producer_version", model.producer_version()}};
  result["inputs"] = Json::array();
  result["outputs"] = Json::array();
  for (const auto& value : graph.input())
    result["inputs"].push_back(value_info(value));
  for (const auto& value : graph.output())
    result["outputs"].push_back(value_info(value));
  for (const auto& metadata : model.metadata_props()) {
    const auto parsed = Json::parse(metadata.value(), nullptr, false);
    result["metadata"][metadata.key()] = parsed.is_discarded() ? Json(metadata.value()) : parsed;
  }
  for (const auto& opset : model.opset_import())
    result["opsets"][opset.domain()] = opset.version();
  std::map<std::string, std::uint64_t> counts;
  graph_counts(graph, counts);
  result["operators"] = counts;
  result["explicit_quantization_nodes"] = counts["QuantizeLinear"] + counts["DequantizeLinear"] +
                                          counts["DynamicQuantizeLinear"] + counts["QLinearConv"] +
                                          counts["QLinearMatMul"];
  std::unordered_map<std::string, const onnx::NodeProto*> producers;
  for (const auto& node : graph.node()) {
    for (const auto& output : node.output())
      producers.emplace(output, &node);
    if (options.nodes)
      result["nodes"].push_back(node_info(node));
  }
  result["tensors"] = Json::array();
  result["unavailable_tensors"] = Json::array();
  tensor_inventory(graph, options, result);
  // Show the real terminal computation, bounded at 128 nodes for each output.
  result["output_producers"] = Json::array();
  for (const auto& output : graph.output()) {
    Json head{{"output", output.name()}, {"nodes", Json::array()}};
    std::vector<std::string> pending{output.name()};
    std::unordered_set<const onnx::NodeProto*> seen;
    for (std::size_t i = 0; i < pending.size() && seen.size() < kMaximumHeadNodes; ++i) {
      const auto found = producers.find(pending[i]);
      if (found == producers.end() || !seen.insert(found->second).second)
        continue;
      head["nodes"].push_back(node_info(*found->second));
      for (const auto& source : found->second->input())
        pending.push_back(source);
    }
    head["bounded"] = seen.size() == kMaximumHeadNodes;
    result["output_producers"].push_back(std::move(head));
  }
  return result;
}

/// Walk nested checkpoint archives within the depth limit and accumulate tensor types.
void inspect_archive(torch::serialize::InputArchive& archive, std::string_view prefix,
                     const Options& options, Json& result,
                     std::map<std::string, std::uint64_t>& types, std::size_t depth = 0) {
  if (depth > kMaximumDepth)
    throw std::invalid_argument("checkpoint nesting exceeds inspection limit");
  c10::IValue semantic_name;
  const bool named = archive.try_read("name", semantic_name) && semantic_name.isString();
  for (const auto& key : archive.keys()) {
    const auto path = prefix.empty() ? key : std::string(prefix) + '.' + key;
    c10::IValue value;
    if (!archive.try_read(key, value))
      throw std::runtime_error("checkpoint member cannot be read: " + path);
    if (value.isObject()) {
      torch::serialize::InputArchive child;
      archive.read(key, child);
      inspect_archive(child, path, options, result, types, depth + 1);
    } else if (value.isTensor()) {
      const auto tensor = value.toTensor();
      const auto name = named && key == "tensor" ? semantic_name.toStringRef() : path;
      ++types[c10::toString(tensor.scalar_type())];
      if (matches(options, name)) {
        auto entry = tensor_info(tensor, options.channels);
        entry["name"] = name;
        entry["archive_member"] = path;
        result["tensors"].push_back(std::move(entry));
      }
    } else if (depth == 0) {
      if (value.isString()) {
        const auto& text = value.toStringRef();
        const auto parsed = Json::parse(text, nullptr, false);
        result["metadata"][key] = parsed.is_discarded() ? Json(text) : parsed;
      } else if (value.isInt())
        result["metadata"][key] = value.toInt();
      else if (value.isDouble())
        result["metadata"][key] = value.toDouble();
      else if (value.isBool())
        result["metadata"][key] = value.toBool();
    }
  }
}

/// Load a native weight archive on CPU and inventory its tensors.
Json inspect_weights(const std::filesystem::path& path, const Options& options) {
  torch::serialize::InputArchive archive;
  archive.load_from(path.string(), at::Device(at::kCPU));
  Json result{{"format", "LibTorch archive"}, {"tensors", Json::array()}};
  std::map<std::string, std::uint64_t> types;
  inspect_archive(archive, {}, options, result, types);
  result["tensor_dtypes"] = types;
  return result;
}

/// Detect mounted model formats by contents and report unsupported pickle payloads.
Json inspect_artifact(const std::filesystem::path& path, const Options& options) {
  // Read mounted paths by their container members. The wrapper strips original suffixes.
  std::ifstream file(path, std::ios::binary);
  std::array<char, 4> signature{};
  if (!file.read(signature.data(), signature.size()))
    throw std::runtime_error("cannot read model: " + path.string());
  if (static_cast<unsigned char>(signature[0]) == 0x80 && signature[1] >= 2 && signature[1] <= 5)
    return {{"format", "Python checkpoint"},
            {"storage", "pickle"},
            {"inspection_unavailable", "Python pickle objects"}};
  if (signature[0] != 'P' || signature[1] != 'K')
    return inspect_onnx(path, options);
  if (signature == std::array<char, 4>{'P', 'K', 3, 4}) {
    bool native = false;
    try {
      caffe2::serialize::PyTorchStreamReader reader(path.string());
      const auto records = reader.getAllRecords();
      native = std::ranges::any_of(records, [](const auto& member) {
        return member == "constants.pkl" || member.starts_with("code/");
      });
      if (!native && reader.hasRecord("data.pkl"))
        return {{"format", "Python checkpoint"},
                {"storage", "zip_pickle"},
                {"inspection_unavailable", "Python pickle objects"}};
    } catch (const c10::Error& error) {
      return {{"format", "ZIP"}, {"inspection_unavailable", error.what_without_backtrace()}};
    }
    if (native)
      return inspect_weights(path, options);
  }
  return {{"format", "ZIP"},
          {"inspection_unavailable", "ZIP has no recognized LibTorch archive records"}};
}

/// Require at least one artifact and validate optional name and detail selectors.
Options arguments(int argc, char** argv) {
  Options options;
  for (int i = 1; i < argc; ++i) {
    const std::string_view argument(argv[i]);
    if (argument == "--nodes")
      options.nodes = true;
    else if (argument == "--channels")
      options.channels = true;
    else if (argument == "--match") {
      if (++i == argc)
        throw std::invalid_argument("--match requires a name fragment");
      options.matches.emplace_back(argv[i]);
    } else if (argument.starts_with("--"))
      throw std::invalid_argument("unknown option: " + std::string(argument));
    else
      options.paths.emplace_back(argument);
  }
  if (options.paths.empty())
    throw std::invalid_argument(
        "usage: model_inspect [--nodes] [--channels] [--match NAME] MODEL.onnx|WEIGHTS.pt ...");
  return options;
}
}  // namespace

/// Inspect the selected artifacts with bounded CPU parallelism and report failures.
int main(int argc, char** argv) {
  try {
    const auto options = arguments(argc, argv);
    at::set_num_threads(2);
    Json report{{"format", "mmltk.model-inspection.v1"}, {"artifacts", Json::array()}};
    for (const auto& path : options.paths) {
      auto artifact = inspect_artifact(path, options);
      artifact["path"] = path.string();
      artifact["file_bytes"] = std::filesystem::file_size(path);
      report["artifacts"].push_back(std::move(artifact));
    }
    std::cout << report.dump(2) << '\n';
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "fatal: model inspection: " << error.what() << '\n';
    return 1;
  }
}
