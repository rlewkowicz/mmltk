/// Selects ONNX protobuf definitions used to load and stage RF-DETR graphs.
#define ONNX_NAMESPACE mmltk_onnx
#include "precision_graph_io.h"
#include "graph/onnx_graph.h"
#include "graph/onnx_metadata.h"
#include "common/math/checked_arithmetic.h"
#include "precision_graph.h"
#include "backend/models/rfdetr/core/class_layout.h"
#include "frameworks/reflection/reflection_metadata.h"
#include "common/io/file_memory.h"
#include <onnx/checker.h>
#include <onnx/shape_inference/implementation.h>
#include <cerrno>
#include <algorithm>
#include <charconv>
#include <fcntl.h>
#include <unistd.h>
#include <functional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>
import mmltk.common.logging.mmltk_logging;

namespace mmltk::backend::models::rfdetr::precision {
namespace {
/// Metadata key for named output roles.
constexpr auto kRoleMetadata = "mmltk.rfdetr.output_role";
/// Metadata key for the persisted class layout.
constexpr auto kClassMetadata = "mmltk.rfdetr.class_layout";
/// Metadata key for the executable output contract.
constexpr auto kContractMetadata = "mmltk.rfdetr.output_contract";

/// Decodes the serialized ONNX model and reports invalid input.
Model parse_model(int fd, const std::filesystem::path& path) {
  Model model;
  if (!model.ParseFromFileDescriptor(fd))
    throw std::runtime_error("failed to parse ONNX model: " + path.string());
  return model;
}

/// Maps ONNX tensor types to inspector spellings, returning unknown for an unsupported element
/// code.
[[nodiscard]] std::string onnx_tensor_dtype_name(const int elem_type) {
  /// Tensor element enumeration used to interpret value declarations.
  using DataType = mmltk_onnx::TensorProto_DataType;
  switch (static_cast<DataType>(elem_type)) {
    case DataType::TensorProto_DataType_FLOAT:
      return "float32";
    case DataType::TensorProto_DataType_FLOAT16:
      return "float16";
    case DataType::TensorProto_DataType_DOUBLE:
      return "float64";
    case DataType::TensorProto_DataType_INT8:
      return "int8";
    case DataType::TensorProto_DataType_INT16:
      return "int16";
    case DataType::TensorProto_DataType_INT32:
      return "int32";
    case DataType::TensorProto_DataType_INT64:
      return "int64";
    case DataType::TensorProto_DataType_UINT8:
      return "uint8";
    case DataType::TensorProto_DataType_UINT16:
      return "uint16";
    case DataType::TensorProto_DataType_BOOL:
      return "bool";
    case DataType::TensorProto_DataType_BFLOAT16:
      return "bfloat16";
    default:
      return "unknown";
  }
}
}  // namespace

void simplify_graph(ONNX_NAMESPACE::ModelProto& model) {
  try {
    mmltk::common::logging::info(
        [](auto& logger) { logger.info("onnx: checking exported model..."); });
    ONNX_NAMESPACE::checker::check_model(model);
    mmltk::common::logging::info(
        [](auto& logger) { logger.info("onnx: running shape inference..."); });
    precision::infer_shapes(model);
    mmltk::common::logging::info(
        [](auto& logger) { logger.info("onnx: shape inference complete"); });
  } catch (const ONNX_NAMESPACE::checker::ValidationError& error) {
    throw std::runtime_error(std::string("RF-DETR ONNX simplify failed: ONNX checker "
                                         "rejected the model: ") +
                             error.what());
  } catch (const ONNX_NAMESPACE::InferenceError& error) {
    throw std::runtime_error(std::string("RF-DETR ONNX simplify failed: ONNX shape inference "
                                         "rejected the model: ") +
                             error.what());
  } catch (const std::exception& error) {
    throw std::runtime_error(std::string("RF-DETR ONNX simplify failed: ") + error.what());
  }
}

void set_native_metadata(Model& model, const ModelClassLayout& layout,
                         const RfdetrOutputContract& contract) {
  append_onnx_metadata(model, kClassMetadata, [&] { return encode_class_layout(layout); });
  append_onnx_metadata(model, kContractMetadata, [&] { return encode_output_contract(contract); });
  ModelInfo info;
  info.class_layout = layout;
  info.output_contract = contract;
  for (const auto& output : model.graph().output())
    info.outputs.push_back(tensor_info(output));
  static_cast<void>(validate_rfdetr_output_layout(info));
  for (int index = 0; index < model.graph().output_size(); ++index) {
    append_onnx_metadata(*model.mutable_graph()->mutable_output(index), kRoleMetadata, [&] {
      return std::string(mmltk::frameworks::reflection::enum_name(info.outputs[index].role));
    });
  }
}

Model read_model(const std::filesystem::path& model_path) {
  const auto file = common::io::FileHandle::open_nonblocking(model_path);
  const auto snapshot = common::io::FileSnapshot::Read(file.get(), model_path);
  auto model = parse_model(file.get(), model_path);
  snapshot.RequireUnchanged(file.get(), model_path);
  return model;
}

TensorInfo tensor_info(const Value& value_info) {
  TensorInfo info;
  info.name = value_info.name();
  for (const auto& metadata : value_info.metadata_props()) {
    if (metadata.key() != kRoleMetadata)
      continue;
    if (info.role != RfdetrOutputRole::Unspecified)
      throw std::invalid_argument("duplicate ONNX output role metadata");
    info.role = mmltk::frameworks::reflection::enum_from_name<RfdetrOutputRole>(metadata.value());
    if (info.role == RfdetrOutputRole::Unspecified)
      throw std::invalid_argument("unresolved ONNX output role metadata");
  }
  if (!value_info.has_type() || !value_info.type().has_tensor_type()) {
    info.dtype = "unknown";
    return info;
  }
  const auto& tensor_type = value_info.type().tensor_type();
  info.dtype = onnx_tensor_dtype_name(tensor_type.elem_type());
  if (!tensor_type.has_shape()) {
    return info;
  }
  info.shape.reserve(static_cast<std::size_t>(tensor_type.shape().dim_size()));
  for (const auto& dimension : tensor_type.shape().dim()) {
    info.shape.push_back(dimension.has_dim_value() ? dimension.dim_value() : -1);
  }
  return info;
}

namespace {
/// Extracts model facts stored in the graph and its interface metadata.
ModelInfo persisted_info(const Model& model, const std::filesystem::path& model_path) {
  const auto& graph = model.graph();
  if (graph.input_size() == 0) {
    throw std::runtime_error("ONNX model has no graph inputs: " + model_path.string());
  }
  ModelInfo info;
  info.backend = "onnx";
  info.model_path = model_path.string();
  info.input = tensor_info(image_input(graph));
  info.outputs.reserve(static_cast<std::size_t>(graph.output_size()));
  for (const auto& output : graph.output()) {
    info.outputs.push_back(tensor_info(output));
  }
  info.deployment = deployment_fact(model);
  for (const auto& metadata : model.metadata_props()) {
    if (metadata.key() == kContractMetadata) {
      if (info.output_contract)
        throw std::invalid_argument("duplicate ONNX output contract metadata");
      info.output_contract = decode_output_contract(metadata.value());
      continue;
    }
    if (metadata.key() != kClassMetadata)
      continue;
    if (info.class_layout)
      throw std::invalid_argument("duplicate ONNX class layout metadata");
    info.class_layout = decode_class_layout(metadata.value());
  }
  return info;
}

/// Resolves stored model facts against externally supplied roles and deployment evidence.
ModelInfo effective_info(const Model& model, const std::filesystem::path& model_path,
                         std::span<const RfdetrNamedOutputRole> roles,
                         std::optional<RfdetrOutputContract> contract,
                         std::optional<DeploymentArtifactFact> external) {
  auto info = persisted_info(model, model_path);
  admit_artifact_fact(info.deployment, external, "authoritative deployment facts disagree");
  info.resolve_outputs(roles, contract);
  return info;
}
}  // namespace

ModelInfo inspect(const Model& model, const std::filesystem::path& model_path,
                  std::span<const RfdetrNamedOutputRole> roles,
                  std::optional<RfdetrOutputContract> contract,
                  std::optional<DeploymentArtifactFact> external) {
  auto info = effective_info(model, model_path, roles, std::move(contract), std::move(external));
  verify_graph_precision(model, info.deployment);
  return info;
}

namespace {
/// Computes expected raw tensor bytes from dimensions and element representation.
std::size_t raw_tensor_size(const Tensor& tensor) {
  const auto count = element_count(tensor);
  std::size_t width;
  switch (tensor.data_type()) {
    case Tensor::INT4:
    case Tensor::UINT4:
    case Tensor::FLOAT4E2M1:
      return count / 2 + count % 2;
    case Tensor::INT8:
    case Tensor::UINT8:
    case Tensor::BOOL:
    case Tensor::FLOAT8E4M3FN:
    case Tensor::FLOAT8E4M3FNUZ:
    case Tensor::FLOAT8E5M2:
    case Tensor::FLOAT8E5M2FNUZ:
      return count;
    case Tensor::INT16:
    case Tensor::UINT16:
    case Tensor::FLOAT16:
    case Tensor::BFLOAT16:
      width = 2;
      break;
    case Tensor::INT32:
    case Tensor::UINT32:
    case Tensor::FLOAT:
      width = 4;
      break;
    case Tensor::INT64:
    case Tensor::UINT64:
    case Tensor::DOUBLE:
    case Tensor::COMPLEX64:
      width = 8;
      break;
    case Tensor::COMPLEX128:
      width = 16;
      break;
    default:
      throw std::invalid_argument("unsupported external ONNX tensor type: " + tensor.name());
  }
  if (count > SIZE_MAX / width)
    throw std::invalid_argument("oversized external tensor: " + tensor.name());
  return count * width;
}

/// Parses a byte extent from external tensor metadata.
std::size_t external_extent(const mmltk_onnx::StringStringEntryProto& field) {
  std::size_t value;
  const auto& text = field.value();
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
  if (error != std::errc{} || end != text.data() + text.size())
    throw std::invalid_argument("invalid external tensor " + field.key());
  return value;
}

/// Visits tensor payloads in serialized graph and attribute storage.
void visit_stored_tensors(Model& model, std::function_ref<void(Tensor&)> visit) {
  const auto sparse = [&](mmltk_onnx::SparseTensorProto& tensor) {
    if (tensor.has_values())
      visit(*tensor.mutable_values());
    if (tensor.has_indices())
      visit(*tensor.mutable_indices());
  };
  const auto attributes = [&](auto& list) {
    for (auto& attr : list) {
      visit_dense_tensors(attr, visit);
      if (attr.has_sparse_tensor())
        sparse(*attr.mutable_sparse_tensor());
      for (auto& tensor : *attr.mutable_sparse_tensors())
        sparse(tensor);
    }
  };
  const auto walk_graph = [&](Graph& root) {
    visit_graphs(root, [&](Graph& graph) {
      for (auto& tensor : *graph.mutable_initializer())
        visit(tensor);
      for (auto& tensor : *graph.mutable_sparse_initializer())
        sparse(tensor);
      for (auto& node : *graph.mutable_node())
        attributes(*node.mutable_attribute());
    });
  };
  walk_graph(*model.mutable_graph());
  for (auto& function : *model.mutable_functions()) {
    const auto walk_attributes = [&](auto& list) {
      attributes(list);
      visit_child_graphs(list, walk_graph);
    };
    walk_attributes(*function.mutable_attribute_proto());
    for (auto& node : *function.mutable_node())
      walk_attributes(*node.mutable_attribute());
  }
  for (auto& training : *model.mutable_training_info()) {
    if (training.has_initialization())
      walk_graph(*training.mutable_initialization());
    if (training.has_algorithm())
      walk_graph(*training.mutable_algorithm());
  }
}

/// Associates a borrowed tensor with the byte range required from a sidecar file.
struct ExternalSpan {
  /// Destination for materialized external data.
  Tensor* tensor;
  /// First byte of the tensor within its external file.
  std::size_t offset;
  /// Expected payload length for the referenced tensor.
  std::size_t bytes;
};

/// Validates external data paths and byte spans, snapshots resolved and named files and optionally
/// loads the tensor data.
void materialize_sidecars(Model& model, const std::filesystem::path& directory,
                          AdmittedGraph::SourceFiles& files, bool payload) {
  // Protobuf containers retain their structure while groups borrow the individual tensors.
  std::map<std::filesystem::path, std::vector<ExternalSpan>> groups;
  const auto base = directory.string();
  visit_stored_tensors(model, [&](Tensor& tensor) {
    if (tensor.data_location() != Tensor::EXTERNAL)
      return;
    std::string location;
    std::size_t offset = 0, length = 0;
    for (const auto& field : tensor.external_data()) {
      if (field.key() == "location")
        location = field.value();
      else if (field.key() == "offset")
        offset = external_extent(field);
      else if (field.key() == "length")
        length = external_extent(field);
    }
    // Use ONNX's own model-relative path admission before opening any span.
    const auto path =
        mmltk_onnx::checker::resolve_external_data_location(base, location, tensor.name());
    auto [it, inserted] = files.try_emplace(path);
    if (inserted) {
      const auto snapshot = common::io::FileSnapshot::ReadIfRegular(path);
      if (!snapshot)
        throw std::runtime_error("external ONNX tensor file disappeared or changed type: " + path);
      it->second = *snapshot;
    }
    // The checker can return a resolved path. Retain the model-relative selection
    // too so a later alias change cannot reuse the previous tensor admission.
    const auto named = directory / location;
    if (named != std::filesystem::path(path)) {
      auto [selected, fresh] = files.try_emplace(named, it->second);
      if (selected->second != it->second)
        throw std::runtime_error("external ONNX tensor selection changed: " + named.string());
      if (fresh)
        selected->second.RequireUnchanged(named);
    }
    const auto bytes = raw_tensor_size(tensor);
    const auto size = it->second.bytes;
    if (offset > size || (length ? length : size - offset) != bytes || bytes > size - offset)
      throw std::invalid_argument("external ONNX tensor span disagrees with its type and shape: " +
                                  path + " (" + tensor.name() + ")");
    groups[path].push_back({&tensor, offset, bytes});
  });
  for (const auto& [path, spans] : groups) {
    const auto file = common::io::FileHandle::open_nonblocking(path);
    const auto& snapshot = files.at(path);
    snapshot.RequireUnchanged(file.get(), path);
    if (!payload)
      continue;
    for (const auto& [tensor, offset, bytes] : spans) {
      auto* raw = tensor->mutable_raw_data();
      raw->resize(bytes);
      try {
        file.pread_all(raw->data(), bytes, offset);
      } catch (const std::runtime_error& error) {
        throw std::runtime_error("failed to read external ONNX tensor " + tensor->name() +
                                 " from " + path.string() + ": " + error.what());
      }
      tensor->set_data_location(Tensor::DEFAULT);
      tensor->clear_external_data();
    }
    snapshot.RequireUnchanged(file.get(), path);
  }
}
}  // namespace

void AdmittedGraph::require_sources_unchanged() const {
  for (const auto& [path, snapshot] : source_files_) {
    if (common::io::FileSnapshot::ReadIfRegular(path) != snapshot)
      throw std::runtime_error("ONNX source changed since admission: " + path.string());
  }
}

ModelInfo verify_prepared_graph(const AdmittedGraph& source, const Model& model) {
  const auto& expected = source.model_info();
  const auto embedded = persisted_info(source.source(), expected.model_path);
  auto reopened = persisted_info(model, expected.model_path);
  if (reopened.output_contract != embedded.output_contract ||
      reopened.class_layout != embedded.class_layout ||
      !std::ranges::equal(reopened.outputs, embedded.outputs, std::ranges::equal_to{},
                          &TensorInfo::role, &TensorInfo::role))
    throw std::runtime_error("prepared graph changed embedded RF-DETR roles or schema");
  reopened.resolve_outputs(source.descriptor_roles_, source.descriptor_contract_);
  require_matching_model_bindings(expected, reopened);
  return reopened;
}

std::filesystem::path onnx_parser_path(const common::io::FileHandle& file) {
  return std::filesystem::path("/proc/self/fd") / std::to_string(file.get());
}

StagedGraph stage_prepared_graph(const AdmittedGraph& source, const Model& model,
                                 const std::optional<std::filesystem::path>& fresh_path) {
  source.require_sources_unchanged();
  const auto target = fresh_path ? *fresh_path : std::filesystem::temp_directory_path();
  common::io::FileHandle writer;
  if (fresh_path) {
    writer = common::io::FileHandle(
        ::open(target.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600));
    if (writer.get() < 0)
      throw std::system_error(errno, std::generic_category(),
                              "creating staged ONNX graph " + target.string());
  } else {
    const common::io::FileHandle directory(
        ::open(target.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC));
    if (directory.get() < 0)
      throw std::system_error(errno, std::generic_category(),
                              "opening temporary ONNX directory " + target.string());
    auto temporary = (onnx_parser_path(directory) / ".mmltk-onnx-XXXXXX").string();
    writer = common::io::FileHandle::create_unique_output(temporary, 0, 0600);
    if (::unlink(temporary.c_str()) != 0)
      throw std::system_error(errno, std::generic_category(),
                              "unlinking private ONNX file in " + target.string());
  }
  if (!model.SerializeToFileDescriptor(writer.get()))
    throw std::runtime_error("writing staged ONNX graph " + target.string());
  if (::fsync(writer.get()) != 0)
    throw std::system_error(errno, std::generic_category(),
                            "syncing staged ONNX graph " + target.string());
  const auto name = fresh_path ? *fresh_path : onnx_parser_path(writer);
  const auto snapshot = common::io::FileSnapshot::Read(writer.get(), name);
  auto file = common::io::FileHandle::open_nonblocking(name);
  snapshot.RequireUnchanged(file.get(), name);
  auto reopened = parse_model(file.get(), name);
  mmltk_onnx::checker::check_model(reopened);
  auto info = verify_prepared_graph(source, reopened);
  if (info.deployment != deployment_fact(model))
    throw std::runtime_error("staged deployment provenance disagrees with prepared graph");
  verify_graph_precision(reopened, info.deployment);
  snapshot.RequireUnchanged(file.get(), name);
  source.require_sources_unchanged();
  return {std::move(file), snapshot, std::move(info)};
}

AdmittedGraph open_source_graph(const std::filesystem::path& path,
                                std::span<const RfdetrNamedOutputRole> roles,
                                std::optional<RfdetrOutputContract> contract,
                                std::optional<DeploymentArtifactFact> external,
                                const DeploymentBuild* build, bool as_supplied,
                                const std::filesystem::path& selected_training_split,
                                bool materialize) {
  const auto source = std::filesystem::absolute(path);
  const auto file = common::io::FileHandle::open_nonblocking(source);
  const auto snapshot = common::io::FileSnapshot::Read(file.get(), source);
  AdmittedGraph admitted;
  admitted.source_ = parse_model(file.get(), source);
  admitted.source_files_.emplace(source, snapshot);
  admitted.descriptor_roles_.assign(roles.begin(), roles.end());
  admitted.descriptor_contract_ = std::move(contract);
  admitted.model_info_ = effective_info(admitted.source(), path, admitted.descriptor_roles_,
                                        admitted.descriptor_contract_, std::move(external));
  if (build) {
    auto effective = *build;
    if (as_supplied && !admitted.model_info_.input.shape.empty() &&
        admitted.model_info_.input.shape.front() > 0)
      effective.batch_size = common::math::checked_cast<int>(
          admitted.model_info_.input.shape.front(), "ONNX batch exceeds deployment capacity");
    admitted.input_ =
        admit_deployment_input(admitted.model_info_, effective, selected_training_split);
    if (build->precision != DeploymentPrecision::Float32)
      check_graph_input(admitted.source(), admitted.input(),
                        build->precision == DeploymentPrecision::MixedInt8Float16);
  }
  const auto& info = admitted.model_info_;
  const bool dynamic = build && admitted.input_.graph_batch < 0;
  materialize_sidecars(admitted.source_, source.parent_path(), admitted.source_files_,
                       materialize || info.deployment || dynamic);
  verify_graph_precision(admitted.source(), info.deployment, dynamic);
  snapshot.RequireUnchanged(file.get(), source);
  admitted.require_sources_unchanged();
  return admitted;
}

AdmittedGraph open_graph(const std::filesystem::path& path, const DeploymentBuild& request,
                         std::span<const RfdetrNamedOutputRole> roles,
                         std::optional<RfdetrOutputContract> contract,
                         const std::filesystem::path& selected_training_split, bool as_supplied,
                         std::optional<DeploymentArtifactFact> external) {
  return open_source_graph(path, roles, std::move(contract), std::move(external), &request,
                           as_supplied, selected_training_split);
}
}  // namespace mmltk::backend::models::rfdetr::precision
