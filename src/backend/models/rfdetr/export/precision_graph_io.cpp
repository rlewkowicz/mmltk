#define ONNX_NAMESPACE mmltk_onnx
#include "precision_graph_io.h"
#include "onnx_graph.h"
#include "precision_graph.h"
#include "src/backend/models/rfdetr/core/class_layout.h"
#include "src/frameworks/reflection/reflection_metadata.h"
#include "src/common/io/file_memory.h"
#include "src/common/io/scoped_fd.h"
#include <onnx/checker.h>
#include <cerrno>
#include <charconv>
#include <fcntl.h>
#include <stdexcept>
#include <system_error>
#include <utility>
namespace mmltk::backend::models::rfdetr::precision {
namespace {
common::io::ScopedFd open_model_file(const std::filesystem::path& path) {
 common::io::ScopedFd file(::open(path.c_str(),O_RDONLY | O_CLOEXEC));
 if (file.get()<0) {
  const auto error=errno;
  throw std::system_error(error,std::generic_category(),"failed to open ONNX model: " + path.string());
 }
 return file;
}
Model parse_model(int fd, const std::filesystem::path& path) {
 Model model;
 if (!model.ParseFromFileDescriptor(fd)) throw std::runtime_error("failed to parse ONNX model: " + path.string());
 return model;
}
void verify_source(const common::io::FileSnapshot& snapshot, int fd, const std::filesystem::path& path) {
 if (common::io::FileSnapshot::Read(fd)!=snapshot) throw std::runtime_error("ONNX source changed while reading: " + path.string());
 snapshot.RequireUnchanged(path);
}
[[nodiscard]] std::string onnx_tensor_dtype_name(const int elem_type) {
 using DataType = mmltk_onnx::TensorProto_DataType;
 switch (static_cast<DataType>(elem_type)) {
  case DataType::TensorProto_DataType_FLOAT: return "float32";
  case DataType::TensorProto_DataType_FLOAT16: return "float16";
  case DataType::TensorProto_DataType_DOUBLE: return "float64";
  case DataType::TensorProto_DataType_INT8: return "int8";
  case DataType::TensorProto_DataType_INT16: return "int16";
  case DataType::TensorProto_DataType_INT32: return "int32";
  case DataType::TensorProto_DataType_INT64: return "int64";
  case DataType::TensorProto_DataType_UINT8: return "uint8";
  case DataType::TensorProto_DataType_UINT16: return "uint16";
  case DataType::TensorProto_DataType_BOOL: return "bool";
  case DataType::TensorProto_DataType_BFLOAT16: return "bfloat16";
  default: return "unknown";
 }
}
} // namespace
Model read_model(const std::filesystem::path& model_path) {
 const auto file=open_model_file(model_path);
 return parse_model(file.get(),model_path);
}
TensorInfo tensor_info(const Value& value_info) {
 TensorInfo info;
 info.name = value_info.name();
 for (const auto& metadata : value_info.metadata_props()) {
  if (metadata.key() != "mmltk.rfdetr.output_role") continue;
  if (info.role != RfdetrOutputRole::Unspecified) throw std::invalid_argument("duplicate ONNX output role metadata");
  info.role = mmltk::frameworks::reflection::enum_from_name<RfdetrOutputRole>(metadata.value());
  if (info.role == RfdetrOutputRole::Unspecified) throw std::invalid_argument("unresolved ONNX output role metadata");
 }
 if (!value_info.has_type() || !value_info.type().has_tensor_type()) {
  info.dtype = "unknown";
  return info;
 }
 const auto& tensor_type = value_info.type().tensor_type();
 info.dtype = onnx_tensor_dtype_name(tensor_type.elem_type());
 if (!tensor_type.has_shape()) { return info; }
 info.shape.reserve(static_cast<std::size_t>(tensor_type.shape().dim_size()));
 for (const auto& dimension : tensor_type.shape().dim()) { info.shape.push_back(dimension.has_dim_value() ? dimension.dim_value() : -1); }
 return info;
}
ModelInfo inspect(const Model& model, const std::filesystem::path& model_path, std::span<const RfdetrNamedOutputRole> roles, std::optional<RfdetrOutputContract> contract) {
 const auto& graph = model.graph();
 if (graph.input_size() == 0) { throw std::runtime_error("ONNX model has no graph inputs: " + model_path.string()); }
 ModelInfo info;
 info.backend = "onnx";
 info.model_path = model_path.string();
 info.input = tensor_info(image_input(graph));
 info.outputs.reserve(static_cast<std::size_t>(graph.output_size()));
 for (const auto& output : graph.output()) { info.outputs.push_back(tensor_info(output)); }
 for (const auto& metadata : model.metadata_props()) {
  if (metadata.key() == "mmltk.rfdetr.output_contract") {
   if (info.output_contract) throw std::invalid_argument("duplicate ONNX output contract metadata");
   info.output_contract = decode_output_contract(metadata.value());
   continue;
  }
  if (metadata.key() != "mmltk.rfdetr.class_layout") continue;
  if (info.class_layout) throw std::invalid_argument("duplicate ONNX class layout metadata");
  info.class_layout = decode_class_layout(metadata.value());
 }
 if (contract) {
  if (info.output_contract && info.output_contract != contract) throw std::invalid_argument("ONNX task/schema metadata disagrees with descriptor");
  info.output_contract = std::move(contract);
 }
 apply_rfdetr_output_roles(info, roles);
 static_cast<void>(validate_rfdetr_output_layout(info));
 if (info.class_layout && info.class_layout->slots.size() != static_cast<std::size_t>(info.num_classes)) throw std::invalid_argument("ONNX class layout disagrees with logits width");
 return info;
}
namespace {
std::size_t raw_tensor_size(const Tensor& tensor) {
 const auto count = element_count(tensor);
 std::size_t width;
 switch (tensor.data_type()) {
  case Tensor::INT4: case Tensor::UINT4: case Tensor::FLOAT4E2M1: return count / 2 + count % 2;
  case Tensor::INT8: case Tensor::UINT8: case Tensor::BOOL: case Tensor::FLOAT8E4M3FN: case Tensor::FLOAT8E4M3FNUZ:
  case Tensor::FLOAT8E5M2: case Tensor::FLOAT8E5M2FNUZ: return count;
  case Tensor::INT16: case Tensor::UINT16: case Tensor::FLOAT16: case Tensor::BFLOAT16: width = 2; break;
  case Tensor::INT32: case Tensor::UINT32: case Tensor::FLOAT: width = 4; break;
  case Tensor::INT64: case Tensor::UINT64: case Tensor::DOUBLE: case Tensor::COMPLEX64: width = 8; break;
  case Tensor::COMPLEX128: width = 16; break;
  default: throw std::invalid_argument("unsupported external ONNX tensor type: " + tensor.name());
 }
 if (count > SIZE_MAX / width) throw std::invalid_argument("oversized external tensor: " + tensor.name());
 return count * width;
}
std::size_t external_extent(const mmltk_onnx::StringStringEntryProto& field) {
 std::size_t value;
 const auto& text = field.value();
 const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
 if (error != std::errc{} || end != text.data() + text.size()) throw std::invalid_argument("invalid external tensor " + field.key());
 return value;
}
void materialize_sidecars(AdmittedGraph& admitted, const std::filesystem::path& directory) {
 std::map<std::filesystem::path, common::io::FileHandle> handles;
 const auto materialize = [&](Tensor& tensor) {
  if (tensor.data_location() != Tensor::EXTERNAL) return;
  std::string location;
  std::size_t offset = 0, length = 0;
  for (const auto& field : tensor.external_data()) {
   if (field.key() == "location") location = field.value();
   else if (field.key() == "offset") offset = external_extent(field);
   else if (field.key() == "length") length = external_extent(field);
  }
  // Use ONNX's own model-relative path admission before opening any span.
  const auto path = mmltk_onnx::checker::resolve_external_data_location(directory.string(), location, tensor.name());
  auto [it, inserted] = handles.try_emplace(path);
  if (inserted) {
   it->second = common::io::FileHandle::open_readonly(path);
   admitted.source_files.try_emplace(path, common::io::FileSnapshot::Read(it->second.get()));
  }
  const auto size = admitted.source_files.at(path).bytes;
  const auto bytes = raw_tensor_size(tensor);
  if (offset > size || (length ? length : size-offset) != bytes || bytes > size-offset)
   throw std::invalid_argument("external ONNX tensor span disagrees with its type and shape: " + path + " (" + tensor.name() + ")");
  auto* raw = tensor.mutable_raw_data();
  raw->resize(bytes);
  it->second.pread_all(raw->data(),bytes,offset);
  tensor.set_data_location(Tensor::DEFAULT);
  tensor.clear_external_data();
 };
 const auto sparse = [&](auto& tensor) { materialize(*tensor.mutable_values()); materialize(*tensor.mutable_indices()); };
 const auto attributes = [&](auto& node) {
  for (auto& attr : *node.mutable_attribute()) {
   if (attr.has_t()) materialize(*attr.mutable_t());
   for (auto& t : *attr.mutable_tensors()) materialize(t);
   if (attr.has_sparse_tensor()) sparse(*attr.mutable_sparse_tensor());
   for (auto& t : *attr.mutable_sparse_tensors()) sparse(t);
  }
 };
 visit_graphs(*admitted.source.mutable_graph(), [&](Graph& graph) {
  for (auto& t : *graph.mutable_initializer()) materialize(t);
  for (auto& t : *graph.mutable_sparse_initializer()) sparse(t);
  for (auto& node : *graph.mutable_node()) attributes(node);
 });
 for (const auto& [path,file] : handles) verify_source(admitted.source_files.at(path),file.get(),path);
}
} // namespace
AdmittedGraph open_graph(const std::filesystem::path& path, const DeploymentBuild& request, std::span<const RfdetrNamedOutputRole> roles,
                         std::optional<RfdetrOutputContract> contract, const std::filesystem::path& selected_training_split) {
 const auto source = std::filesystem::absolute(path);
 const auto file = open_model_file(source);
 const auto snapshot = common::io::FileSnapshot::Read(file.get());
 auto model = parse_model(file.get(),source);
 auto info = inspect(model,path,roles,std::move(contract));
 auto input = admit_deployment_input(info,request,selected_training_split);
 if(request.precision != DeploymentPrecision::Float32) check_graph_input(model,input,request.precision == DeploymentPrecision::MixedInt8Float16);
 AdmittedGraph admitted{std::move(model),std::move(input),{{source,snapshot}}};
 materialize_sidecars(admitted,source.parent_path());
 verify_source(snapshot,file.get(),source);
 return admitted;
}
} // namespace mmltk::backend::models::rfdetr::precision
