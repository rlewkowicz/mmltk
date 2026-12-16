module;
#include "src/backend/ml/cuda/tensor_readback.h"
#include "src/frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "src/backend/models/rfdetr/core/class_artifact.h"
#include "src/backend/ml/runtime/analysis_provider.h"
#include "src/backend/ml/runtime/backend_factory.h"
#include "src/backend/ml/runtime/tensorrt_runtime.h"
#include "src/backend/models/rfdetr/contract/workflow_requests.h"
#include "src/backend/models/rfdetr/contract/output_roles.h"
#include "src/backend/models/rfdetr/core/model_state.h"
#include "src/backend/models/rfdetr/core/class_layout.h"
#include "src/backend/models/rfdetr/core/artifact_publication.h"
#include "src/backend/models/rfdetr/core/detail/traced_graph.h"
#include "src/backend/models/rfdetr/core/detection_types.h"
#define ONNX_NAMESPACE onnx_torch
#include <cuda_runtime_api.h>
#include <torch/csrc/jit/frontend/tracer.h>
#include <torch/csrc/jit/serialization/export.h>
#include <torch/csrc/onnx/onnx.h>
#include <torch/script.h>
#undef ONNX_NAMESPACE
#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <stop_token>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include "src/backend/models/rfdetr/core/model.h"
module mmltk.backend.models.rfdetr.model_export;
import mmltk.backend.ml.cuda.torch_scope;
import mmltk.backend.models.rfdetr.model_export.onnx_lowering;
import mmltk.common.logging.mmltk_logging;
namespace mmltk::backend::models::rfdetr {
namespace runtime = mmltk::backend::ml::runtime;
namespace torch_cuda = mmltk::backend::ml::cuda;
namespace {
// Bind attribute identities before lowering replaces their GetAttr producers.
void assign_parameter_origins(torch::jit::Graph& graph, const std::unordered_map<std::string, std::string>& members) {
 const auto root = graph.current_scope()->getRoot();
 for (auto* node : graph.nodes()) {
  if (node->kind() != c10::prim::GetAttr) continue;
  const auto found = members.find(node->s(c10::attr::name));
  if (found == members.end()) continue;
  const auto& name = found->second;
  node->setScope(root->push(c10::Symbol::scope(name)));
  const auto owner = name.rfind('.');
  if (owner == std::string::npos) continue;
  const auto scope = root->push(c10::Symbol::scope(name.substr(0, owner)));
  for (const auto& use : node->output()->uses()) {
   // Only weight-bearing slots identify their operation's module. A parameter
   // used as activation or as a residual cannot change its consumer's origin.
   const auto kind = use.user->kind();
   if ((use.offset == 1 && (kind == c10::aten::linear || kind == c10::aten::_convolution || kind == c10::aten::conv2d)) ||
       (use.offset == 2 && (kind == c10::aten::layer_norm || kind == c10::aten::native_layer_norm)))
    use.user->setScope(scope);
  }
 }
}
void erase_unused_module_self_input(const std::shared_ptr<torch::jit::Graph>& graph) {
 if (!graph->inputs().empty() && graph->inputs().front()->type()->kind() == c10::TypeKind::ClassType) { graph->eraseInput(0); }
}
void assign_onnx_tensor_names(const std::shared_ptr<torch::jit::Graph>& graph, const ModelTask task) {
 const std::size_t expected_outputs = RfdetrOutputSchema::count(task);
 if (graph->inputs().size() != 1U || graph->outputs().size() != expected_outputs) throw std::runtime_error("RF-DETR ONNX graph does not expose the task prediction tensors");
 graph->inputs().front()->setDebugName("pixel_values");
 std::size_t index = 0;
 RfdetrOutputSchema::visit([&]<RfdetrOutputRole>(RfdetrOutputPolicy facts) {
  if (facts.supports(task)) graph->outputs()[index++]->setDebugName(std::string(facts.name));
 });
}
}  // namespace
void trace_model_onnx(NativeRfDetrModel& model, const std::filesystem::path& staged_model, const int opset_version, const int batch_size, const bool simplify, const std::stop_token stop,
 torch_cuda::TensorReadbackBuffers& readback) {
 if (stop.stop_requested()) throw ArtifactPublicationCancelled{};
 validate_supported_onnx_export_opset(opset_version);
 // Immutable sources can share sealed tensor storage; mutable sources take a
 // detached snapshot. Every snapshot has independent mode, caches and graphs.
 auto snapshot = model.make_inference_clone(batch_size, CompilationMode::kNone);
 auto& technical_model = *snapshot;
 technical_model.set_force_pytorch_deformable_attn(true);
 technical_model.set_force_math_attention(true);
 torch::NoGradGuard no_grad;
 mmltk::frameworks::gpu::TerminalCudaRetirementOwner retirement(1U);
 auto terminal = mmltk::frameworks::gpu::ReserveTerminalCudaLease(retirement);
 try {
  const torch::Tensor reference = technical_model.parameters().front();
  const torch::Tensor dummy_pixels = torch::zeros({batch_size, 3, model.config().resolution, model.config().resolution}, reference.options());
  const torch::Tensor dummy_mask = torch::zeros({batch_size, model.config().resolution, model.config().resolution}, torch::TensorOptions().dtype(torch::kBool).device(reference.device()));
  auto compilation_unit = std::make_shared<torch::jit::CompilationUnit>();
  auto class_type = torch::jit::ClassType::create("__torch__.NativeRfDetrOnnxExport", compilation_unit, true);
  torch::jit::Module export_module(compilation_unit, class_type);
  std::unordered_map<std::string, std::string> registered_names;
  const auto register_tensor = [&](const auto& item, bool buffer) {
   // Preserve the exported tensor names. Disambiguate the rare collision
   // between flattened paths while retaining the exact registered origin.
   auto alias = item.key();
   std::ranges::replace(alias, '.', '_');
   if (registered_names.contains(alias)) {
    const auto prefix = alias + "_";
    auto suffix = registered_names.size();
    do { alias = prefix + std::to_string(suffix++); } while (registered_names.contains(alias));
   }
   registered_names.emplace(alias, item.key());
   if (buffer)
    export_module.register_buffer(alias, item.value());
   else
    export_module.register_parameter(alias, item.value(), false);
  };
  for (const auto& tensor : technical_model.named_parameters(true)) register_tensor(tensor, false);
  for (const auto& tensor : technical_model.named_buffers(true)) register_tensor(tensor, true);
  const auto task = model.config().task;
  auto traced = torch::jit::tracer::trace({dummy_pixels}, [&technical_model, dummy_mask, task](torch::jit::Stack args) {
   const auto outputs = technical_model.forward_for_onnx_trace(NestedTensor{args[0].toTensor(), dummy_mask});
   torch::jit::Stack stack;
   stack.reserve(RfdetrOutputSchema::count(task));
   RfdetrOutputProjection::visit(outputs.main, [&]<RfdetrOutputRole Role>(RfdetrOutputPolicy facts, const auto& tensor) {
    if (!facts.supports(task)) return;
    if constexpr (std::is_same_v<std::remove_cvref_t<decltype(tensor)>, torch::Tensor>) {
     stack.emplace_back(tensor);
    } else if (tensor) {
     stack.emplace_back(*tensor);
    } else if constexpr (Role == RfdetrOutputRole::Keypoints) {
     throw std::runtime_error("keypoint export omitted its task output");
    }
   });
   return stack;
  }, [](const torch::autograd::Variable&) { return ""; }, false, false, &export_module);
  detail::install_recorded_forward(export_module, *compilation_unit, traced.first->graph);
  std::unordered_map<std::string, at::Tensor> lowering_initializers;
  const auto collect = [&](const std::string& name, const at::Tensor& value) { lowering_initializers.emplace(name, value); };
  for (const auto& tensor : export_module.named_parameters(true)) { collect(tensor.name, tensor.value); }
  for (const auto& tensor : export_module.named_buffers(true)) { collect(tensor.name, tensor.value); }
  const auto graph = traced.first->graph;
  assign_parameter_origins(*graph, registered_names);
  lower_graph_for_onnx_export({
   .graph = graph.get(),
   .initializer_context = &lowering_initializers,
   .find_initializer = [](const void* opaque, const std::string& name) noexcept -> const void* {
   const auto& values = *static_cast<const std::unordered_map<std::string, at::Tensor>*>(opaque);
   const auto found = values.find(name);
   return found == values.end() ? nullptr : std::addressof(found->second);
  },
   .readback = &readback,
  });
  erase_unused_module_self_input(graph);
  assign_onnx_tensor_names(graph, task);
  std::unordered_map<std::string, std::unordered_map<std::int64_t, std::string>> dynamic_axes;
  auto exported =
   torch::jit::export_onnx(graph, {}, static_cast<std::int64_t>(opset_version), dynamic_axes, false, ::torch::onnx::OperatorExportTypes::ONNX, true, false, {}, true, false, staged_model.string());
  const auto& model_proto = std::get<0>(exported);
  if (model_proto == nullptr) { throw std::runtime_error("torch::jit::export_onnx returned a null ONNX model"); }
  write_onnx_model_bytes(torch::jit::serialize_model_proto_to_string(model_proto), staged_model, model.class_layout()->record(), {1U, task, model.config().keypoints_per_class});
  if (stop.stop_requested()) throw ArtifactPublicationCancelled{};
  if (simplify) { simplify_onnx_model_file(staged_model, stop); }
  const auto reopened = load_onnx_model_info(staged_model);
  if (!reopened.class_layout || *reopened.class_layout != model.class_layout()->record()) throw std::runtime_error("ONNX export lost its class layout");
 } catch (...) {
  // An export may have enqueued snapshot reads before lowering/publication
  // fails. Keep the snapshot alive if its physical CUDA settlement fails.
  const auto device = technical_model.parameters().front().device();
  if (device.is_cuda()) {
   auto status = cudaSetDevice(device.index());
   if (status == cudaSuccess) status = cudaStreamSynchronize(reinterpret_cast<cudaStream_t>(torch_cuda::current_torch_cuda_stream(device.index())));
   if (status != cudaSuccess) std::move(terminal).Install(mmltk::frameworks::gpu::TerminalCudaCustody::Share(std::move(snapshot)), status);
  }
  throw;
 }
}
void export_model_onnx(NativeRfDetrModel& model, const ExportOnnxRequest& request, runtime::BorrowedCommandStream stream, std::stop_token stop, torch_cuda::TensorReadbackBuffers& readback,
 std::shared_ptr<const ClassArtifactAdmission> weights, ArtifactDestination observed) {
 const auto inputs = class_artifact_paths(request.weights_path, request.class_layout_path);
 require_distinct_artifact_paths(inputs, std::array{request.output_path});
 common::io::StagingDirectory trace(std::filesystem::temp_directory_path() / "model.onnx", ".", ".trace-XXXXXX", "stage native RF-DETR trace");
 const auto baseline = trace.path() / "model.onnx";
 trace_model_onnx(model, baseline, request.opset_version, request.deployment.batch_size, request.simplify, stop, readback);
 DeploymentGraph source(baseline, {}, request.deployment, stop, {.trace_source = std::move(weights), .calibration_device = request.device_id, .calibration_stream = stream});
 source.RequireDestinations(std::array{request.output_path}, {}, inputs);
 source.Publish(request.output_path, request.device_id, stream, stop, {}, std::move(observed));
}
void export_onnx(NativeRfDetrModel& model, const ExportOnnxRequest& request) {
 validate_export_onnx_request(request);
 if (!request.onnx_path.empty()) throw std::invalid_argument("model-taking export requires a native source");
 auto observed = ArtifactDestination::Observe(request.output_path);
 torch_cuda::TensorReadbackBuffers readback;
 const auto stream = request.deployment.precision == DeploymentPrecision::MixedInt8Float16 ? torch_cuda::current_torch_cuda_stream(request.device_id) : 0;
 export_model_onnx(model, request, {stream, true}, {}, readback, nullptr, std::move(observed));
}
void export_onnx(const ExportOnnxRequest& request) {
 ExportOnnxSession session;
 const auto stream = torch_cuda::current_torch_cuda_stream(request.device_id);
 session.Run(request, {.native_handle = stream, .valid = true});
}
struct ExportOnnxSession::State final {
 mmltk::frameworks::gpu::TerminalCudaRetirementOwner terminal{1};
 mmltk::frameworks::gpu::TerminalCudaRetirementLease lease = mmltk::frameworks::gpu::ReserveTerminalCudaLease(terminal);
 torch_cuda::TensorReadbackBuffers readback;
 std::unique_ptr<NativeRfDetrModel> model;
 std::filesystem::path weights_path;
 std::shared_ptr<const ClassArtifactAdmission> admission;
 std::string preset_name;
 int resolution = 0;
 int device = -1;
 runtime::BorrowedCommandStream command_stream{};
 [[nodiscard]] cudaError_t Close() noexcept;
 void Run(const ExportOnnxRequest& request, runtime::BorrowedCommandStream execution_stream, std::stop_token stop, const std::function<void(const std::filesystem::path&)>& published,
  std::shared_ptr<const ClassArtifactAdmission> selected);
};
ExportOnnxSession::ExportOnnxSession() : state_(std::make_shared<State>()) {}
ExportOnnxSession::~ExportOnnxSession() { static_cast<void>(Close()); }
ModelExportStatus ExportOnnxSession::Close() noexcept {
 if (!state_) return close_status_;
 const auto status = state_->Close();
 if (status != cudaSuccess) {
  close_status_ = static_cast<ModelExportStatus>(status);
  auto* owner = state_.get();
  std::move(owner->lease).Install(mmltk::frameworks::gpu::TerminalCudaCustody::Share(std::move(state_)), status);
 }
 return static_cast<ModelExportStatus>(status);
}
cudaError_t ExportOnnxSession::State::Close() noexcept {
 if (!model) return cudaSuccess;
 const auto selected = cudaSetDevice(device);
 if (selected != cudaSuccess) return selected;
 const auto settled = cudaStreamSynchronize(reinterpret_cast<cudaStream_t>(command_stream.native_handle));
 if (settled != cudaSuccess) return settled;
 try {
  readback.ReleaseSettled();
 } catch (...) { return cudaErrorUnknown; }
 model.reset();
 return cudaSuccess;
}
void ExportOnnxSession::Run(const ExportOnnxRequest& request, const runtime::BorrowedCommandStream command_stream, const std::stop_token stop,
 const std::function<void(const std::filesystem::path&)>& published, std::shared_ptr<const ClassArtifactAdmission> selected) {
 if (!state_) throw std::runtime_error("RF-DETR export session is terminally closed");
 if (stop.stop_requested()) return;
 if (!command_stream) throw std::invalid_argument("RF-DETR ONNX export command stream is invalid");
 validate_export_onnx_request(request);
 struct BoundExportCall final {
  State* state;
  const ExportOnnxRequest* request;
  runtime::BorrowedCommandStream command_stream;
  std::stop_token stop;
  std::shared_ptr<const ClassArtifactAdmission> selected;
  const std::function<void(const std::filesystem::path&)>* published;
 } call{
  .state = state_.get(),
  .request = &request,
  .command_stream = command_stream,
  .stop = stop,
  .selected = std::move(selected),
  .published = &published,
 };
 try {
  torch_cuda::run_on_torch_cuda_stream(request.device_id, command_stream.native_handle, &call, [](void* opaque) {
   auto& bound = *static_cast<BoundExportCall*>(opaque);
   bound.state->Run(*bound.request, bound.command_stream, bound.stop, *bound.published, std::move(bound.selected));
  });
 } catch (const ArtifactPublicationCancelled&) { static_cast<void>(Close()); } catch (...) {
  const auto failure = std::current_exception();
  static_cast<void>(Close());
  std::rethrow_exception(failure);
 }
}
void ExportOnnxSession::State::Run(const ExportOnnxRequest& request, const runtime::BorrowedCommandStream execution_stream, const std::stop_token stop,
 const std::function<void(const std::filesystem::path&)>& published, std::shared_ptr<const ClassArtifactAdmission> selected) {
 if (stop.stop_requested()) return;
 auto observed = ArtifactDestination::Observe(request.output_path, stop);
 if (!request.onnx_path.empty()) {
  if (!selected) selected = std::make_shared<ClassArtifactAdmission>(request.onnx_path, request.class_layout_path, nullptr, stop);
  if (!selected->Matches(request.onnx_path, request.class_layout_path, stop)) throw std::invalid_argument("ONNX export input differs from admitted model");
  DeploymentGraph source(
   request.onnx_path, {std::move(selected)}, request.deployment, stop, {.simplify = request.simplify, .calibration_device = request.device_id, .calibration_stream = execution_stream});
  source.Publish(request.output_path, request.device_id, execution_stream, stop, {}, std::move(observed));
  if (published) published(request.output_path);
  return;
 }
 if (selected) {
  selected->RequireUnchanged(stop);
  if (!selected->Matches(request.weights_path, request.class_layout_path, stop)) throw std::invalid_argument("ONNX export input differs from admitted model");
 }
 if (!model || !admission->Matches(request.weights_path, request.class_layout_path, stop) || command_stream != execution_stream || weights_path != request.weights_path ||
     preset_name != request.preset_name || resolution != request.resolution || device != request.device_id) {
  auto next_weights_path = request.weights_path;
  auto next_preset_name = request.preset_name;
  if (model) {
   const auto status = Close();
   if (status != cudaSuccess) throw runtime::CudaOperationError{status, "RF-DETR export session rebind"};
  }
  auto resolved = resolve_model_state(request.weights_path, request.preset_name, request.resolution, request.class_layout_path, std::move(selected), stop);
  if (stop.stop_requested()) return;
  auto next_model = std::make_unique<NativeRfDetrModel>(resolved.artifacts.config, resolved.artifacts.class_layout);
  auto& technical_model = (*next_model);
  technical_model.commit_normalized_state(technical_model.stage_normalized_state(resolved.model_state.entries(), detail::NormalizedModelStateAdmission::RequiredCore));
  technical_model.to(torch::Device(torch::kCUDA, static_cast<c10::DeviceIndex>(request.device_id)));
  admission = std::move(resolved.model_state.class_artifact);
  model = std::move(next_model);
  weights_path = std::move(next_weights_path);
  preset_name = std::move(next_preset_name);
  resolution = request.resolution;
  device = request.device_id;
  command_stream = execution_stream;
  // Close can now settle this exact candidate even when completion rejects it.
  admission->RequireUnchanged(stop);
 }
 export_model_onnx(*model, request, execution_stream, stop, readback, admission, std::move(observed));
 if (published) published(request.output_path);
 readback.Release();
}
}  // namespace mmltk::backend::models::rfdetr
