#define ONNX_NAMESPACE mmltk_onnx
#include "precision_graph_io.h"
#include "onnx_graph.h"
#include "src/common/math/checked_arithmetic.h"
#include "precision_graph.h"
#include "src/backend/models/rfdetr/core/class_layout.h"
#include "src/frameworks/reflection/reflection_metadata.h"
#include "src/common/io/file_memory.h"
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
constexpr auto kRoleMetadata = "mmltk.rfdetr.output_role";
constexpr auto kClassMetadata = "mmltk.rfdetr.class_layout";
constexpr auto kContractMetadata = "mmltk.rfdetr.output_contract";
constexpr auto kDeploymentMetadata = "mmltk.rfdetr.deployment";
Model parse_model(int fd, const std::filesystem::path& path) {
 Model model;
 if (!model.ParseFromFileDescriptor(fd)) throw std::runtime_error("failed to parse ONNX model: " + path.string());
 return model;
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
void simplify_graph(ONNX_NAMESPACE::ModelProto& model) {
 try {
  mmltk::common::logging::info([](auto& logger) { logger.info("onnx: checking exported model..."); });
  ONNX_NAMESPACE::checker::check_model(model);
  mmltk::common::logging::info([](auto& logger) { logger.info("onnx: running shape inference..."); });
  precision::infer_shapes(model);
  mmltk::common::logging::info([](auto& logger) { logger.info("onnx: shape inference complete"); });
 } catch (const ONNX_NAMESPACE::checker::ValidationError& error) {
  throw std::runtime_error(std::string("RF-DETR ONNX simplify failed: ONNX checker "
                                       "rejected the model: ") +
                           error.what());
 } catch (const ONNX_NAMESPACE::InferenceError& error) {
  throw std::runtime_error(std::string("RF-DETR ONNX simplify failed: ONNX shape inference "
                                       "rejected the model: ") +
                           error.what());
 } catch (const std::exception& error) { throw std::runtime_error(std::string("RF-DETR ONNX simplify failed: ") + error.what()); }
}
void set_native_metadata(Model& model,const ModelClassLayout& layout,const RfdetrOutputContract& contract) {
 auto* metadata = model.add_metadata_props();
 metadata->set_key(kClassMetadata);
 metadata->set_value(encode_class_layout(layout));
 metadata = model.add_metadata_props();
 metadata->set_key(kContractMetadata);
 metadata->set_value(encode_output_contract(contract));
 ModelInfo info;
 info.class_layout = layout;
 info.output_contract = contract;
 for (const auto& output : model.graph().output()) info.outputs.push_back(tensor_info(output));
 static_cast<void>(validate_rfdetr_output_layout(info));
 for (int index = 0; index < model.graph().output_size(); ++index) {
  auto* role = model.mutable_graph()->mutable_output(index)->add_metadata_props();
  role->set_key(kRoleMetadata);
  role->set_value(std::string(mmltk::frameworks::reflection::enum_name(info.outputs[index].role)));
 }
}
Model read_model(const std::filesystem::path& model_path) {
 const auto file = common::io::FileHandle::open_nonblocking(model_path);
 const auto snapshot=common::io::FileSnapshot::Read(file.get(),model_path);
 auto model=parse_model(file.get(),model_path);
 snapshot.RequireUnchanged(file.get(),model_path);
 return model;
}
namespace {
// Walk backwards from observable results. A dead cast, initializer or Q/DQ pair
// cannot certify a deployment. Nested graph captures rejoin their owning scope.
struct NumericalGraph {
 bool half=false, quantized=false, weighted_int8=false;
 int opset{};
 void type(int value,const std::string& name) {
  require_supported_floating_type(value,name);
  if (value==Tensor::UNDEFINED) throw std::invalid_argument("unknown reachable ONNX tensor type: "+name);
  half |= value==Tensor::FLOAT16;
 }
 Names inspect_scope(const Graph& graph) {
  if (graph.sparse_initializer_size()) throw std::invalid_argument("sparse ONNX initializers cannot certify RF-DETR deployment precision");
  Index index(graph);
  Names visited, captures;
  std::vector<std::string> pending;
  for (const auto& output:graph.output()) pending.push_back(output.name());
  while (!pending.empty()) {
   auto name=std::move(pending.back());
   pending.pop_back();
   if (name.empty() || !visited.insert(name).second) continue;
   const auto* value=index.declaration(name);
   const auto* tensor=index.constant(name);
   const auto* node=index.producer(name);
   if (value) {
    if (!value->type().has_tensor_type()) throw std::invalid_argument("unresolved reachable ONNX tensor type: "+name);
    type(value->type().tensor_type().elem_type(),name);
   }
   if (tensor) type(tensor->data_type(),name);
   if (!node) {
    if (!tensor) captures.insert(name);
    continue;
   }
   if (!value && !tensor) throw std::invalid_argument("cannot infer the precision of reachable ONNX value: "+name);
   const auto& op=node->op_type();
   if (!standard_domain(node->domain()) || !mmltk_onnx::OpSchemaRegistry::Instance()->GetSchema(op,opset,""))
    throw std::invalid_argument("deployment precision of unknown operation is unverified: "+node->name());
   if (op=="Cast") type(integer(*node,"to",0),name);
   if (op=="Constant") {
    for (const auto& a:node->attribute()) if (a.has_t()) type(a.t().data_type(),name);
   }
   if (one_of(op,{"QLinearConv","QLinearMatMul","MatMulInteger","ConvInteger","DynamicQuantizeLinear"}))
    throw std::invalid_argument("unsupported quantized deployment operation: "+name);
   if (one_of(op,{"QuantizeLinear","DequantizeLinear"})) {
    quantized=true;
    const auto* point=node->input_size()>2 ? index.constant(node->input(2)) : nullptr;
    if (!point || point->data_type()!=Tensor::INT8 || (op=="QuantizeLinear" && integer(*node,"output_dtype",Tensor::INT8)!=Tensor::INT8))
     throw std::invalid_argument("RF-DETR Q/DQ requires signed INT8: "+name);
    if (op=="DequantizeLinear") {
     if (const auto* values=index.constant(node->input(0)); values && values->data_type()!=Tensor::INT8)
      throw std::invalid_argument("RF-DETR dequantization input disagrees with its signed zero point: "+name);
    }
   }
   if (one_of(op,{"Conv","MatMul","Gemm"}) && node->input_size()>=2) {
    const auto* activation=index.producer(node->input(0));
    const auto* weights=index.producer(node->input(1));
    if (activation && weights && activation->op_type()=="DequantizeLinear" && weights->op_type()=="DequantizeLinear" &&
        activation->input_size()>=2 && weights->input_size()>=2) {
     const auto* q=index.producer(activation->input(0));
     const auto* values=index.constant(weights->input(0));
     weighted_int8 |= q && q->op_type()=="QuantizeLinear" && values && values->data_type()==Tensor::INT8;
    }
   }
   visit_child_graphs(node->attribute(),[&](const Graph& child){
    for (const auto& capture:inspect_scope(child)) pending.push_back(capture);
   });
   for (const auto& input:node->input()) pending.push_back(input);
  }
  for (const auto& input:graph.input()) captures.erase(input.name());
  return captures;
 }
 explicit NumericalGraph(const Model& model) {
  if (model.functions_size()) throw std::invalid_argument("local ONNX functions cannot certify RF-DETR deployment precision");
  // Keep declarations and graph serialization supplied by the caller intact.
  // The registry propagates element types from operator schemas and attributes,
  // including intermediate values that have no user-authored value_info.
  for (const auto& domain:model.opset_import()) if (standard_domain(domain.domain()))
   opset=common::math::checked_cast<int>(domain.version(),"invalid ONNX deployment opset");
  Model inferred(model);
  mmltk_onnx::shape_inference::InferShapes(inferred,mmltk_onnx::OpSchemaRegistry::Instance(),mmltk_onnx::ShapeInferenceOptions(true,1));
  if (!inspect_scope(inferred.graph()).empty()) throw std::invalid_argument("unresolved reachable ONNX inputs cannot certify precision");
 }
};
void verify_declared_precision(const Model& model,const DeploymentArtifactFact& fact) {
 const NumericalGraph evidence(model);
 const bool mixed=fact.precision==DeploymentPrecision::MixedInt8Float16;
 if (mixed!=evidence.quantized || (mixed && !evidence.weighted_int8) || evidence.half!=(fact.precision!=DeploymentPrecision::Float32))
  throw std::invalid_argument("deployment precision disagrees with reachable ONNX computation");
}
}
void clear_deployment_fact(Model& model) {
 auto* metadata=model.mutable_metadata_props();
 for (int i=metadata->size();i-- > 0;)
  if (metadata->Get(i).key()==kDeploymentMetadata) metadata->DeleteSubrange(i,1);
}
void set_deployment_fact(Model& model, const DeploymentArtifactFact& fact) {
 for (auto& item : *model.mutable_metadata_props()) {
  if (item.key() == kDeploymentMetadata) { item.set_value(encode_deployment_fact(fact)); return; }
 }
 auto* item = model.add_metadata_props();
 item->set_key(kDeploymentMetadata);
 item->set_value(encode_deployment_fact(fact));
}
TensorInfo tensor_info(const Value& value_info) {
 TensorInfo info;
 info.name = value_info.name();
 for (const auto& metadata : value_info.metadata_props()) {
  if (metadata.key() != kRoleMetadata) continue;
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
namespace {
ModelInfo persisted_info(const Model& model,const std::filesystem::path& model_path,bool verify_precision=true) {
 const auto& graph = model.graph();
 if (graph.input_size() == 0) { throw std::runtime_error("ONNX model has no graph inputs: " + model_path.string()); }
 ModelInfo info;
 info.backend = "onnx";
 info.model_path = model_path.string();
 info.input = tensor_info(image_input(graph));
 info.outputs.reserve(static_cast<std::size_t>(graph.output_size()));
 for (const auto& output : graph.output()) { info.outputs.push_back(tensor_info(output)); }
 for (const auto& metadata : model.metadata_props()) {
  if (metadata.key() == kDeploymentMetadata) {
   if (info.deployment) throw std::invalid_argument("duplicate ONNX deployment provenance");
   info.deployment = decode_deployment_fact(metadata.value());
   if (verify_precision) verify_declared_precision(model,*info.deployment);
   continue;
  }
  if (metadata.key() == kContractMetadata) {
   if (info.output_contract) throw std::invalid_argument("duplicate ONNX output contract metadata");
   info.output_contract = decode_output_contract(metadata.value());
   continue;
  }
  if (metadata.key() != kClassMetadata) continue;
  if (info.class_layout) throw std::invalid_argument("duplicate ONNX class layout metadata");
  info.class_layout = decode_class_layout(metadata.value());
 }
 return info;
}
ModelInfo resolve_info(ModelInfo info,std::span<const RfdetrNamedOutputRole> roles,std::optional<RfdetrOutputContract> contract) {
 if (contract) {
  if (info.output_contract && info.output_contract != contract) throw std::invalid_argument("ONNX task/schema metadata disagrees with descriptor");
  info.output_contract = std::move(contract);
 }
 apply_rfdetr_output_roles(info, roles);
 static_cast<void>(validate_rfdetr_output_layout(info));
 if (info.class_layout && info.class_layout->slots.size() != static_cast<std::size_t>(info.num_classes)) throw std::invalid_argument("ONNX class layout disagrees with logits width");
 return info;
}
ModelInfo effective_info(const Model& model,const std::filesystem::path& model_path,std::span<const RfdetrNamedOutputRole> roles,std::optional<RfdetrOutputContract> contract,std::optional<DeploymentArtifactFact> external) {
 auto info=persisted_info(model,model_path,false);
 if (external && info.deployment && external!=info.deployment) throw std::invalid_argument("authoritative deployment facts disagree");
 if (external) info.deployment=std::move(external);
 return resolve_info(std::move(info),roles,std::move(contract));
}
} // namespace
ModelInfo inspect(const Model& model, const std::filesystem::path& model_path, std::span<const RfdetrNamedOutputRole> roles, std::optional<RfdetrOutputContract> contract,std::optional<DeploymentArtifactFact> external) {
 auto info=effective_info(model,model_path,roles,std::move(contract),std::move(external));
 if (info.deployment) verify_declared_precision(model,*info.deployment);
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
void visit_stored_tensors(Model& model, std::function_ref<void(Tensor&)> visit) {
 const auto sparse = [&](mmltk_onnx::SparseTensorProto& tensor) {
  if (tensor.has_values()) visit(*tensor.mutable_values());
  if (tensor.has_indices()) visit(*tensor.mutable_indices());
 };
 const auto attributes = [&](auto& list) {
  for (auto& attr : list) {
   if (attr.has_t()) visit(*attr.mutable_t());
   for (auto& tensor : *attr.mutable_tensors()) visit(tensor);
   if (attr.has_sparse_tensor()) sparse(*attr.mutable_sparse_tensor());
   for (auto& tensor : *attr.mutable_sparse_tensors()) sparse(tensor);
  }
 };
 const auto walk_graph = [&](Graph& root) {
  visit_graphs(root, [&](Graph& graph) {
   for (auto& tensor : *graph.mutable_initializer()) visit(tensor);
   for (auto& tensor : *graph.mutable_sparse_initializer()) sparse(tensor);
   for (auto& node : *graph.mutable_node()) attributes(*node.mutable_attribute());
  });
 };
 walk_graph(*model.mutable_graph());
 for (auto& function : *model.mutable_functions()) {
  const auto walk_attributes = [&](auto& list) {
   attributes(list);
   visit_child_graphs(list, walk_graph);
  };
  walk_attributes(*function.mutable_attribute_proto());
  for (auto& node : *function.mutable_node()) walk_attributes(*node.mutable_attribute());
 }
 for (auto& training : *model.mutable_training_info()) {
  if (training.has_initialization()) walk_graph(*training.mutable_initialization());
  if (training.has_algorithm()) walk_graph(*training.mutable_algorithm());
 }
}
struct ExternalSpan {
 Tensor* tensor;
 std::size_t offset, bytes;
};
void materialize_sidecars(Model& model, const std::filesystem::path& directory, AdmittedGraph::SourceFiles& files,bool payload) {
 // Protobuf containers retain their structure while groups borrow the individual tensors.
 std::map<std::filesystem::path, std::vector<ExternalSpan>> groups;
 const auto base = directory.string();
 visit_stored_tensors(model, [&](Tensor& tensor) {
  if (tensor.data_location() != Tensor::EXTERNAL) return;
  std::string location;
  std::size_t offset = 0, length = 0;
  for (const auto& field : tensor.external_data()) {
   if (field.key() == "location") location = field.value();
   else if (field.key() == "offset") offset = external_extent(field);
   else if (field.key() == "length") length = external_extent(field);
  }
  // Use ONNX's own model-relative path admission before opening any span.
  const auto path = mmltk_onnx::checker::resolve_external_data_location(base, location, tensor.name());
  auto [it, inserted] = files.try_emplace(path);
  if (inserted) {
   const auto snapshot = common::io::FileSnapshot::ReadIfRegular(path);
   if (!snapshot) throw std::runtime_error("external ONNX tensor file disappeared or changed type: " + path);
   it->second = *snapshot;
  }
  // The checker can return a resolved path. Retain the model-relative selection
  // too so a later alias change cannot reuse the previous tensor admission.
  const auto named=directory/location;
  if (named!=std::filesystem::path(path)) {
   auto [selected,fresh]=files.try_emplace(named,it->second);
   if (selected->second!=it->second) throw std::runtime_error("external ONNX tensor selection changed: "+named.string());
   if (fresh) selected->second.RequireUnchanged(named);
  }
  const auto bytes = raw_tensor_size(tensor);
  const auto size = it->second.bytes;
  if (offset > size || (length ? length : size - offset) != bytes || bytes > size - offset)
   throw std::invalid_argument("external ONNX tensor span disagrees with its type and shape: " + path + " (" + tensor.name() + ")");
  groups[path].push_back({&tensor, offset, bytes});
 });
 for (const auto& [path, spans] : groups) {
  const auto file = common::io::FileHandle::open_nonblocking(path);
  const auto& snapshot = files.at(path);
  snapshot.RequireUnchanged(file.get(), path);
  if (!payload) continue;
  for (const auto& [tensor, offset, bytes] : spans) {
   auto* raw = tensor->mutable_raw_data();
   raw->resize(bytes);
   try {
    file.pread_all(raw->data(), bytes, offset);
   } catch (const std::runtime_error& error) {
    throw std::runtime_error("failed to read external ONNX tensor " + tensor->name() + " from " + path.string() + ": " + error.what());
   }
   tensor->set_data_location(Tensor::DEFAULT);
   tensor->clear_external_data();
  }
  snapshot.RequireUnchanged(file.get(), path);
 }
}
} // namespace
void AdmittedGraph::require_sources_unchanged() const {
 for (const auto& [path, snapshot] : source_files_) {
  if (common::io::FileSnapshot::ReadIfRegular(path) != snapshot) throw std::runtime_error("ONNX source changed since admission: " + path.string());
 }
}
void verify_prepared_graph(const AdmittedGraph& source,const Model& model) {
 const auto& expected=source.model_info();
 const auto embedded=persisted_info(source.source(),expected.model_path,false);
 auto reopened=persisted_info(model,expected.model_path,false);
 if(reopened.output_contract!=embedded.output_contract || reopened.class_layout!=embedded.class_layout ||
    !std::ranges::equal(reopened.outputs,embedded.outputs,std::ranges::equal_to{},&TensorInfo::role,&TensorInfo::role))
  throw std::runtime_error("prepared graph changed embedded RF-DETR roles or schema");
 const auto actual=resolve_info(std::move(reopened),source.descriptor_roles_,source.descriptor_contract_);
 if(actual.input.name!=expected.input.name || actual.input.shape!=expected.input.shape || actual.input.dtype!=expected.input.dtype ||
    actual.class_layout!=expected.class_layout || actual.output_contract!=expected.output_contract || actual.outputs.size()!=expected.outputs.size())
  throw std::runtime_error("mixed graph changed RF-DETR outputs or class meaning");
 for(std::size_t i=0;i<actual.outputs.size();++i) {
  const auto& a=actual.outputs[i]; const auto& e=expected.outputs[i];
  if(a.name!=e.name || a.role!=e.role || a.dtype!=e.dtype || (a.shape.size()!=e.shape.size() || !std::ranges::equal(e.shape,a.shape,[](auto before,auto after){return before<0 || before==after;}))) throw std::runtime_error("mixed graph changed output binding: "+e.name);
 }
}
void stage_prepared_graph(const AdmittedGraph& source,const Model& model,const std::filesystem::path& fresh_path) {
 source.require_sources_unchanged();
 // The caller owns private staging and its cleanup. Exclusive creation protects
 // existing files, including aliases of a calibration or model input.
 {
  common::io::FileHandle file(::open(fresh_path.c_str(),O_CREAT|O_EXCL|O_WRONLY|O_CLOEXEC,0600));
  if(file.get()<0) throw std::system_error(errno,std::generic_category(),"creating staged ONNX graph "+fresh_path.string());
  if(!model.SerializeToFileDescriptor(file.get())) throw std::runtime_error("writing staged ONNX graph "+fresh_path.string());
  if(::fsync(file.get())!=0) throw std::system_error(errno,std::generic_category(),"syncing staged ONNX graph "+fresh_path.string());
 }
 auto reopened=read_model(fresh_path);
 mmltk_onnx::checker::check_model(reopened);
 if (persisted_info(reopened,fresh_path).deployment != persisted_info(model,fresh_path,false).deployment) throw std::runtime_error("staged deployment provenance disagrees with prepared graph");
 verify_prepared_graph(source,reopened);
 source.require_sources_unchanged();
}
AdmittedGraph open_source_graph(const std::filesystem::path& path,std::span<const RfdetrNamedOutputRole> roles,
                                std::optional<RfdetrOutputContract> contract,std::optional<DeploymentArtifactFact> external,
                                const DeploymentBuild* build,bool as_supplied,const std::filesystem::path& selected_training_split,bool materialize) {
 const auto source = std::filesystem::absolute(path);
 const auto file = common::io::FileHandle::open_nonblocking(source);
 const auto snapshot = common::io::FileSnapshot::Read(file.get(), source);
 AdmittedGraph admitted;
 admitted.source_ = parse_model(file.get(), source);
 admitted.source_files_.emplace(source, snapshot);
 admitted.descriptor_roles_.assign(roles.begin(),roles.end());
 admitted.descriptor_contract_=std::move(contract);
 admitted.model_info_=effective_info(admitted.source(),path,admitted.descriptor_roles_,admitted.descriptor_contract_,std::move(external));
 if (build) {
  auto effective = *build;
  if (as_supplied && !admitted.model_info_.input.shape.empty() && admitted.model_info_.input.shape.front() > 0)
   effective.batch_size = common::math::checked_cast<int>(admitted.model_info_.input.shape.front(),"ONNX batch exceeds deployment capacity");
  admitted.input_ = admit_deployment_input(admitted.model_info_, effective, selected_training_split);
  if (build->precision != DeploymentPrecision::Float32) check_graph_input(admitted.source(), admitted.input(), build->precision == DeploymentPrecision::MixedInt8Float16);
 }
 const auto& info=admitted.model_info_;
 const bool dynamic=build && admitted.input_.graph_batch<0;
 materialize_sidecars(admitted.source_, source.parent_path(), admitted.source_files_,materialize || info.deployment || dynamic);
 if (info.deployment) verify_declared_precision(admitted.source(),*info.deployment);
 if (dynamic) {
  const bool quantized=info.deployment ? info.deployment->precision==DeploymentPrecision::MixedInt8Float16 : NumericalGraph(admitted.source()).quantized;
  if ((info.input.dtype!="float32" && info.input.dtype!="float16") || quantized)
   throw std::invalid_argument("dynamic RF-DETR profiles require floating ONNX");
 }
 snapshot.RequireUnchanged(file.get(), source);
 admitted.require_sources_unchanged();
 return admitted;
}
AdmittedGraph open_graph(const std::filesystem::path& path, const DeploymentBuild& request, std::span<const RfdetrNamedOutputRole> roles,
                         std::optional<RfdetrOutputContract> contract, const std::filesystem::path& selected_training_split, bool as_supplied,std::optional<DeploymentArtifactFact> external) {
 return open_source_graph(path,roles,std::move(contract),std::move(external),&request,as_supplied,selected_training_split);
}
} // namespace mmltk::backend::models::rfdetr::precision
