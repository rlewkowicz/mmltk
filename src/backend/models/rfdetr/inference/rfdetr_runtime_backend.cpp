module;
#include "src/backend/models/rfdetr/contract/preset_catalog.h"
#include "src/backend/models/rfdetr/contract/output_roles.h"
#include "src/backend/models/rfdetr/core/class_artifact.h"
#include "prediction_capacity.h"
#include "src/frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "analysis_delivery.h"
#include "src/frameworks/gpu/image/image_failure.h"
#include "prediction_count.h"
#include <c10/util/Exception.h>
#include <cuda_runtime.h>
#include <ATen/cuda/CUDAGraph.h>
#include "src/backend/ml/runtime/analysis_activity.h"
#include "src/backend/ml/runtime/analysis_capture.h"
#include "src/backend/ml/runtime/detector_execution.h"
#include <exception>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <fstream>
#include "src/backend/models/rfdetr/core/artifact_publication.h"
#include "src/common/io/file_digest.h"
#include "src/common/io/staging_directory.h"
#include "src/common/math/checked_arithmetic.h"
#include <mutex>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>
#include "src/backend/models/rfdetr/core/detection_types.h"
#include "src/backend/models/rfdetr/core/postprocess.h"
#include "src/backend/ml/runtime/analysis_storage.h"
#include "src/backend/ml/runtime/backend_factory.h"
#include "src/backend/ml/runtime/tensorrt_runtime.h"
#include "src/backend/models/rfdetr/contract/artifacts.h"
#include "src/backend/models/rfdetr/contract/workflow_requests.h"
#include "src/backend/models/rfdetr/core/model_info.h"
#include <torch/types.h>
#include <torch/serialize.h>
// CLEANUP-IGNORE: This runtime-backend unit imports the concrete artifact and tensor owners used by its boundary.
#include "src/backend/models/rfdetr/core/model_state.h"
module mmltk.backend.models.rfdetr.inference.runtime_backend;
// CLEANUP-IGNORE: Runtime-backend and validation units import distinct concrete owners at their separate implementation
// boundaries.
import mmltk.backend.ml.cuda.torch_scope;
// CLEANUP-IGNORE: The runtime backend's artifact resolver starts a distinct import suffix from validation
// orchestration.
import mmltk.backend.models.rfdetr.model_export;
namespace mmltk::backend::models::rfdetr {
namespace runtime = mmltk::backend::ml::runtime;
runtime::RuntimeStatus rfdetr_physical_failure(const std::exception_ptr& failure) noexcept {
 if (!failure) return runtime::kRuntimeSuccess;
 try {
  std::rethrow_exception(failure);
 } catch (const c10::AcceleratorError& error) { return runtime::runtime_physical_failure(error.get_error_code()); } catch (...) {
  return runtime::runtime_physical_failure(failure);
 }
}
namespace {
[[noreturn]] void throw_invalid_artifact_kind() { throw std::invalid_argument("RF-DETR inference artifact discriminator is invalid"); }
[[nodiscard]] at::ScalarType torch_type(runtime::RuntimeElementType type) {
 switch (type) {
  case runtime::RuntimeElementType::Float16: return at::kHalf;
  case runtime::RuntimeElementType::Float32: return at::kFloat;
  case runtime::RuntimeElementType::Int32: return at::kInt;
  case runtime::RuntimeElementType::Int64: return at::kLong;
  case runtime::RuntimeElementType::Bool: return torch::kBool;
 }
 throw std::invalid_argument("unsupported RF-DETR runtime element type");
}
[[nodiscard]] std::size_t element_bytes(runtime::RuntimeElementType type) {
 switch (type) {
  case runtime::RuntimeElementType::Float16: return 2U;
  case runtime::RuntimeElementType::Float32:
  case runtime::RuntimeElementType::Int32: return 4U;
  case runtime::RuntimeElementType::Int64: return 8U;
  case runtime::RuntimeElementType::Bool: return 1U;
 }
 throw std::invalid_argument("unsupported RF-DETR runtime element type");
}
void close_runtime_backend(RfdetrRuntimeBackend& backend, const std::string_view operation) {
 const auto status = backend.Close();
 if (status != cudaSuccess) throw runtime::CudaOperationError{status, operation};
}
[[nodiscard]] std::size_t checked_element_count(const runtime::RuntimeShape& shape, std::size_t element_size) {
 std::size_t count = 1U;
 for (std::size_t index = 0U; index < shape.rank; ++index) {
  const auto extent = shape.extents[index];
  if (extent <= 0 || count > kMaximumPredictionTensorBytes / element_size / static_cast<std::size_t>(extent)) { throw std::invalid_argument("RF-DETR output has an invalid resolved shape"); }
  count *= static_cast<std::size_t>(extent);
 }
 return count;
}
void validate_static_resolution(const runtime::RuntimeModelInfo& model, std::uint32_t requested) {
 if (model.input.shape.rank != 4U) { throw std::invalid_argument("RF-DETR input must use NCHW rank four"); }
 const auto height = model.input.shape.extents[2];
 const auto width = model.input.shape.extents[3];
 if (height <= 0 || width <= 0 || height != width) { throw std::invalid_argument("RF-DETR input must be statically square"); }
 if (requested != 0U && (height != static_cast<std::int64_t>(requested) || width != static_cast<std::int64_t>(requested))) {
  throw std::invalid_argument("RF-DETR artifact resolution does not match the request");
 }
}
}  // namespace
ResolvedInferenceArtifact RfdetrRuntimeBackendOptions::Resolve() const {
 if (lane.stop.stop_requested()) throw RfdetrArtifactAdmissionCancelled{};
 return resolve_inference_artifact(artifacts, backend, deployment, selection);
}
ResolvedInferenceArtifact resolve_inference_artifact(
 const ModelArtifactRequest& artifacts, std::optional<InferenceArtifactKind> backend, std::optional<DeploymentBuild> deployment, ArtifactEvidence selection) {
 using enum InferenceArtifactKind;
 if (!backend) {
  const auto input = artifacts.single_input_kind();
  backend = deployment ? TensorRt : input;
 }
 const auto resolved = [&](const std::filesystem::path& input, std::optional<InferenceArtifactKind> build_source = {}) {
  return ResolvedInferenceArtifact{.kind = *backend, .path = std::filesystem::absolute(input), .build_source = build_source, .selection = std::move(selection), .deployment = std::move(deployment)};
 };
 if (deployment && (backend == Onnx || backend == TensorRt) && artifacts.onnx_path.empty() && artifacts.tensorrt_path.empty() && !artifacts.weights_path.empty())
  return resolved(artifacts.weights_path, Weights);
 switch (*backend) {
  case Weights:
   if (deployment) throw std::invalid_argument("RF-DETR graph preparation requires ONNX or TensorRT execution");
   if (artifacts.weights_path.empty()) throw std::invalid_argument("RF-DETR weights backend requires a weights artifact");
   return resolved(artifacts.weights_path);
  case Onnx:
   if (artifacts.onnx_path.empty()) throw std::invalid_argument("RF-DETR ONNX backend requires an ONNX artifact");
   return resolved(artifacts.onnx_path);
  case TensorRt:
   if (!artifacts.tensorrt_path.empty()) return resolved(artifacts.tensorrt_path);
   if (!artifacts.onnx_path.empty()) return resolved(artifacts.onnx_path, Onnx);
   throw std::invalid_argument("RF-DETR TensorRT backend requires TensorRT or ONNX input");
 }
 throw_invalid_artifact_kind();
}
ModelArtifactRequest select_inference_artifact(const ModelArtifactRequest& artifacts, const ResolvedInferenceArtifact& resolved) {
 ModelArtifactRequest selected;
 selected.preset_name = artifacts.preset_name;
 selected.resolution = artifacts.resolution;
 selected.class_layout_path = artifacts.class_layout_path;
 switch (resolved.input_kind()) {
  case InferenceArtifactKind::Weights: selected.weights_path = resolved.path; break;
  case InferenceArtifactKind::Onnx: selected.onnx_path = resolved.path; break;
  case InferenceArtifactKind::TensorRt: selected.tensorrt_path = resolved.path; break;
  default: throw_invalid_artifact_kind();
 }
 return selected;
}
ResolvedModelArtifacts describe_inference_artifact(const ModelArtifactRequest& request, const ResolvedInferenceArtifact& artifact, const std::uint32_t resolution, std::stop_token stop) {
 switch (artifact.input_kind()) {
  case InferenceArtifactKind::Weights:
   return resolve_model_state(artifact.path, request.preset_name, static_cast<int>(resolution), request.class_layout_path, artifact.selection.proof, stop).artifacts;
  case InferenceArtifactKind::Onnx:
  case InferenceArtifactKind::TensorRt: break;
  default: throw_invalid_artifact_kind();
 }
 ResolvedModelArtifacts result;
 result.input_kind = inference_backend_spelling(artifact.input_kind());
 result.input_path = artifact.path;
 result.onnx_path = request.onnx_path;
 result.tensorrt_path = request.tensorrt_path;
 result.model_id = artifact.path.stem().string();
 result.artifact_root = artifact.path.parent_path();
 const PresetCatalogEntry* preset = nullptr;
 if (!request.preset_name.empty()) {
  preset = find_preset_catalog_entry(request.preset_name);
  if (preset == nullptr) { throw std::invalid_argument("unknown RF-DETR preset override: " + request.preset_name); }
 } else {
  preset = infer_model_preset_from_path(artifact.path);
 }
 if (preset == nullptr) { throw std::invalid_argument("unable to infer RF-DETR preset from inference artifact"); }
 result.config = native_config_from_preset(*preset);
 result.preset_name = result.config.preset_name;
 result.config.resolution = static_cast<int>(resolution);
 result.automatic_num_queries_cap = result.config.num_queries;
 result.source_num_queries = result.config.num_queries;
 result.source_num_select = result.config.num_select;
 return result;
}
struct RfdetrRuntimeBackend::Installation final {
 InferenceArtifactKind kind;
 std::optional<PostprocessSelectionMethod> selection_method;
 ArtifactEvidence evidence;
 std::optional<DeploymentArtifactFact> deployment;
 std::unique_ptr<common::io::StagingDirectory> storage;
};
struct RfdetrRuntimeBackend::State final {
 enum class Cleanup : std::uint8_t { Pending, Releasing, Closed };
 std::shared_ptr<const Installation> installation;
 std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner> retirement;
 mmltk::frameworks::gpu::PinnedHostBuffer::Operations operations;
 std::recursive_mutex cleanup_mutex;
 std::atomic<Cleanup> cleanup{Cleanup::Pending};
 std::shared_ptr<const ResolvedClassLayout> layout;
 RfdetrOutputContract output_contract;
 std::vector<RfdetrNamedOutputRole> output_roles;
 std::unique_ptr<PostprocessLane> postprocess;
 // On uncertain capture settlement the provider stays in terminal custody
 // with its allocator pool, the engine bindings and the actual result slot.
 std::shared_ptr<void> capturing;
 RfdetrOutputRoles resolved_roles;
 // Sized once. A prospective Run can form this span while another call closes the lane.
 std::vector<runtime::RuntimeTensorBuffer> buffers;
 struct OutputWorkspace {
  std::vector<torch::Tensor> tensors;
  std::shared_ptr<PredictionCountStorage> counts;
  std::vector<std::shared_ptr<PostprocessedSelection>> selections;
 } outputs;
 runtime::AnalysisOutputCapacity analysis_capacity;
};
RfdetrRuntimeBackend::RfdetrRuntimeBackend(std::shared_ptr<runtime::RuntimeBackend> lane, std::shared_ptr<const Installation> installation, std::uint32_t static_resolution,
 std::size_t maximum_detections, std::shared_ptr<const ResolvedClassLayout> layout, RfdetrOutputContract output_contract, std::vector<RfdetrNamedOutputRole> output_roles,
 std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner> retirement, mmltk::frameworks::gpu::PinnedHostBuffer::Operations operations)
    : lane_(std::move(lane)), static_resolution_(static_resolution), maximum_detections_(maximum_detections), state_(std::make_shared<State>()) {
 state_->installation = std::move(installation);
 state_->retirement = std::move(retirement);
 state_->operations = operations;
 validate_prediction_candidates(maximum_detections_);
 if (!lane_) { throw std::invalid_argument("invalid RF-DETR runtime options"); }
 state_->layout = std::move(layout);
 state_->output_contract = std::move(output_contract);
 state_->output_roles = std::move(output_roles);
 state_->layout->require_execution();
 state_->postprocess = std::make_unique<PostprocessLane>(state_->layout, state_->installation->selection_method);
 struct Preparation {
  PostprocessLane* postprocess;
  int device;
 } preparation{state_->postprocess.get(), lane_->device()};
 mmltk::backend::ml::cuda::run_on_torch_cuda_stream(lane_->device(), lane_->command_stream().native_handle, &preparation, [](void* opaque) {
  auto& call = *static_cast<Preparation*>(opaque);
  call.postprocess->Prepare(torch::Device(torch::kCUDA, static_cast<c10::DeviceIndex>(call.device)));
 });
 const auto& model = lane_->model_info();
 auto projected = project_runtime_model(model, backend_name());
 projected.output_contract = state_->output_contract;
 projected.class_layout = state_->layout->record();
 apply_rfdetr_output_roles(projected, state_->output_roles);
 state_->resolved_roles = validate_rfdetr_output_layout(projected);
 const auto& logits = model.outputs[*state_->resolved_roles.index<RfdetrOutputRole::Logits>()];
 const auto& boxes = model.outputs[*state_->resolved_roles.index<RfdetrOutputRole::Boxes>()];
 if ((logits.element_type != runtime::RuntimeElementType::Float16 && logits.element_type != runtime::RuntimeElementType::Float32) || boxes.element_type != logits.element_type ||
     logits.shape.extents[1] <= 0 || boxes.shape.extents[1] != logits.shape.extents[1] ||
     (boxes.shape.extents[0] > 0 && logits.shape.extents[0] > 0 && boxes.shape.extents[0] != logits.shape.extents[0])) {
  throw std::invalid_argument("RF-DETR logits and boxes have incompatible shapes or types");
 }
 auto& capacity = state_->analysis_capacity;
 capacity.candidates =
  static_cast<std::uint32_t>(PredictionCapacity::Resolve(maximum_detections_, 1, logits.shape.extents[1], logits.shape.extents[2], 1, 1, false, state_->layout->eligible_count()).candidates);
 const auto& joints = state_->output_contract.keypoints_per_class;
 if (!joints.empty()) capacity.joints = *std::ranges::max_element(joints);
 if (const auto index = state_->resolved_roles.index<RfdetrOutputRole::Masks>()) {
  const auto& masks = model.outputs[*index];
  if (masks.element_type != logits.element_type || masks.shape.extents[1] != logits.shape.extents[1] || masks.shape.extents[2] <= 0 || masks.shape.extents[3] <= 0 ||
      (masks.shape.extents[0] > 0 && logits.shape.extents[0] > 0 && masks.shape.extents[0] != logits.shape.extents[0]))
   throw std::invalid_argument("RF-DETR masks have incompatible shape or type");
  capacity.mask_height = mmltk::common::math::checked_cast<std::uint32_t>(masks.shape.extents[2], "invalid RF-DETR mask height");
  capacity.mask_width = mmltk::common::math::checked_cast<std::uint32_t>(masks.shape.extents[3], "invalid RF-DETR mask width");
  capacity.mask_type = masks.element_type == runtime::RuntimeElementType::Float16 ? runtime::AnalysisElementType::Float16 : runtime::AnalysisElementType::Float32;
 }
 state_->outputs.tensors.resize(model.output_count);
 state_->buffers.resize(model.output_count);
}
RfdetrRuntimeBackend::~RfdetrRuntimeBackend() = default;
RfdetrRuntimeBackend::RfdetrRuntimeBackend(RfdetrRuntimeBackend&&) noexcept = default;
RfdetrRuntimeBackend& RfdetrRuntimeBackend::operator=(RfdetrRuntimeBackend&&) noexcept = default;
void RfdetrRuntimeBackend::RequireSourcesUnchanged(std::stop_token stop) const { state_->installation->evidence.RequireNamedSourcesUnchanged(stop); }
bool RfdetrRuntimeBackend::sources_match(std::stop_token stop) const {
 try {
  RequireSourcesUnchanged(stop);
 } catch (const ArtifactPublicationCancelled&) { throw; } catch (const std::runtime_error&) {
  return false;
 }  // A fresh admission distinguishes changed files from a genuine read failure.
 return true;
}
const std::optional<DeploymentArtifactFact>& RfdetrRuntimeBackend::deployment() const noexcept { return state_->installation->deployment; }
std::string_view RfdetrRuntimeBackend::backend_name() const { return inference_backend_spelling(state_->installation->kind); }
const RfdetrOutputContract& RfdetrRuntimeBackend::output_contract() const noexcept { return state_->output_contract; }
runtime::AnalysisOutputCapacity RfdetrRuntimeBackend::analysis_capacity() const noexcept { return state_->analysis_capacity; }
bool RfdetrRuntimeBackend::has_masks() const noexcept { return state_->resolved_roles.index<RfdetrOutputRole::Masks>().has_value(); }
const runtime::RuntimeShape& RfdetrRuntimeBackend::logits_shape() const noexcept { return model_info().outputs[*state_->resolved_roles.index<RfdetrOutputRole::Logits>()].shape; }
std::uint32_t RfdetrRuntimeBackend::static_resolution() const noexcept { return static_resolution_; }
const std::shared_ptr<const ClassArtifactAdmission>& RfdetrRuntimeBackend::class_artifact() const noexcept { return state_->installation->evidence.proof; }
std::string RfdetrRuntimeBackend::artifact_sha256() const { return common::io::sha256_hex(class_artifact()->file()->sha256); }
const std::shared_ptr<const ResolvedClassLayout>& RfdetrRuntimeBackend::class_layout() const noexcept { return state_->layout; }
std::int32_t RfdetrRuntimeBackend::device() const noexcept { return lane_->device(); }
std::uintptr_t RfdetrRuntimeBackend::stream() const noexcept { return lane_->command_stream().native_handle; }
runtime::RuntimeElementType RfdetrRuntimeBackend::input_element_type() const noexcept { return lane_->model_info().input.element_type; }
const runtime::RuntimeModelInfo& RfdetrRuntimeBackend::model_info() const noexcept { return lane_->model_info(); }
runtime::RuntimeSubmission RfdetrRuntimeBackend::Prime(const runtime::RuntimeTensorBuffer& input) { return Submit(input, {}, {}, false, 0.F, runtime::RuntimeExecutionPurpose::Prime); }
runtime::RuntimeSubmission RfdetrRuntimeBackend::Run(const runtime::RuntimeTensorBuffer& input, std::span<runtime::AnalysisAnnotationStorage> annotations, std::span<RfdetrOutputSelection> selections,
 bool include_masks, float confidence_threshold, runtime::DetectorExecution* timing) {
 if (!(confidence_threshold >= 0.0F && confidence_threshold <= 1.0F)) throw std::invalid_argument("RF-DETR confidence threshold must be finite and between zero and one");
 if (input.shape.rank != 4U || input.shape.extents[0] <= 0 || annotations.size() != static_cast<std::size_t>(input.shape.extents[0])) {
  throw std::invalid_argument("RF-DETR annotation count must equal the input batch");
 }
 if (!selections.empty() && selections.size() != annotations.size()) throw std::invalid_argument("RF-DETR selection count must equal the input batch");
 return Submit(input, annotations, selections, include_masks, confidence_threshold, runtime::RuntimeExecutionPurpose::Inference, timing);
}
runtime::RuntimeSubmission RfdetrRuntimeBackend::Submit(const runtime::RuntimeTensorBuffer& input, std::span<runtime::AnalysisAnnotationStorage> annotations,
 std::span<RfdetrOutputSelection> selections, bool include_masks, float confidence_threshold, runtime::RuntimeExecutionPurpose purpose, runtime::DetectorExecution* timing,
 runtime::CapturedAnalysis* capture) {
 const std::int64_t batch = input.shape.extents[0];
 if (state_->cleanup.load() != State::Cleanup::Pending || !state_->retirement->admission_open()) throw std::runtime_error("RF-DETR runtime storage is retired");
 const auto& logits = model_info().outputs[*state_->resolved_roles.index<RfdetrOutputRole::Logits>()];
 for (const auto& annotation : annotations) {
  const auto capacity = PredictionCapacity::Resolve(std::min(maximum_detections_, annotation.value_capacity), static_cast<std::size_t>(batch), logits.shape.extents[1], logits.shape.extents[2],
   annotation.source_region.width, annotation.source_region.height,
   include_masks && selections.empty() && annotation.masks.address && annotation.masks.element_type == runtime::AnalysisElementType::Uint8, state_->layout->eligible_count());
  if (!annotation.source_region.valid()) throw std::invalid_argument("RF-DETR annotation region or capacity is invalid");
  validate_analysis_output(annotation, capacity.candidates);
 }
 struct Context final {
  RfdetrRuntimeBackend* owner;
  std::int64_t batch;
  std::span<runtime::AnalysisAnnotationStorage> annotations;
  std::span<RfdetrOutputSelection> selections;
  bool include_masks;
  float confidence_threshold;
  CountReadback readback;
  bool prepared = false;
  void ResetProducts() const noexcept {
   for (auto& annotation : annotations) reset_analysis_output(annotation, *owner->state_->layout);
   std::ranges::fill(selections, RfdetrOutputSelection{});
  }
 } context{this, batch, annotations, selections, include_masks, confidence_threshold, capture ? CountReadback::Replay : CountReadback::Immediate};
 const runtime::RuntimeOutputBinding binding{
  .context = &context,
  .bind =
   [](void* opaque, std::int32_t device, std::uintptr_t stream_value, std::span<runtime::RuntimeTensorBuffer> buffers) {
  auto& call = *static_cast<Context*>(opaque);
  auto& owner = *call.owner;
  if (device != owner.lane_->device() || stream_value != owner.lane_->command_stream().native_handle || buffers.size() != owner.model_info().output_count) {
   throw std::runtime_error("RF-DETR output binding received the wrong lane");
  }
  auto& state = *owner.state_;
  if (!state.retirement->admission_open()) throw std::runtime_error("RF-DETR runtime storage is retired");
  call.ResetProducts();
  call.prepared = true;
  // A separately borrowed selection keeps its view of the previous mask binding.
  auto& slots = state.outputs.selections;
  slots.resize(call.selections.size());
  for (auto& slot : slots) {
   if (slot && slot.use_count() == 1) slot->mask_logits.reset();
  }
  const auto options = torch::TensorOptions().device(torch::kCUDA, device);
  for (std::size_t index = 0U; index < buffers.size(); ++index) {
   runtime::RuntimeShape shape = owner.model_info().outputs[index].shape;
   shape.extents[0] = call.batch;
   const auto type = owner.model_info().outputs[index].element_type;
   const auto count = checked_element_count(shape, element_bytes(type));
   const at::IntArrayRef extents(shape.extents.data(), shape.rank);
   auto& tensor = state.outputs.tensors[index];
   // A deferred per-image mask view keeps this exact binding across later submissions.
   const bool retained_mask = state.resolved_roles.index<RfdetrOutputRole::Masks>() == index && tensor.defined() && tensor.storage().use_count() > 1;
   if (!tensor.defined() || retained_mask) {
    tensor = torch::empty(extents, options.dtype(torch_type(type)));
    if (auto* activity = runtime::AnalysisActivity::current) ++activity->output_allocations;
   } else {
    if (auto* activity = runtime::AnalysisActivity::current; activity && count * element_bytes(type) > tensor.storage().nbytes()) ++activity->output_allocations;
    tensor.resize_(extents);
   }
   buffers[index] = {
    .device_data = tensor.data_ptr(),
    .capacity_bytes = count * element_bytes(type),
    .shape = shape,
    .element_type = type,
   };
  }
 },
  .discard = [](void* opaque) noexcept {
  auto& call = *static_cast<Context*>(opaque);
  if (call.prepared) call.ResetProducts();
 },
 };
 const runtime::RuntimeContinuation continuation{
  .context = &context,
  .enqueue =
   [](void* opaque, std::int32_t device, std::uintptr_t stream_value) {
  auto& call = *static_cast<Context*>(opaque);
  auto& owner = *call.owner;
  if (device != owner.lane_->device() || stream_value != owner.lane_->command_stream().native_handle) { throw std::runtime_error("RF-DETR continuation received the wrong lane"); }
  mmltk::backend::ml::cuda::run_on_torch_cuda_stream(device, stream_value, opaque, [](void* bound_context) {
   auto& bound_call = *static_cast<Context*>(bound_context);
   auto& bound_owner = *bound_call.owner;
   const auto bound_device = bound_owner.lane_->device();
   const auto bound_stream = bound_owner.lane_->command_stream();
   auto& state = *bound_owner.state_;
   if (state.analysis_capacity.candidates) PredictionCountStorage::Prepare(state.outputs.counts, bound_call.annotations.size(), bound_device, state.retirement, state.operations);
   const auto& roles = state.resolved_roles;
   for (std::size_t index = 0U; index < bound_call.annotations.size(); ++index) {
    auto& annotation = bound_call.annotations[index];
    const auto limit = std::min<std::size_t>(state.analysis_capacity.candidates, annotation.value_capacity);
    if (limit == 0) continue;
    const auto& region = annotation.source_region;
    const bool defer_masks = !bound_call.selections.empty();
    OutputTensors tensors;
    RfdetrOutputProjection::visit(tensors, [&]<RfdetrOutputRole Role>(RfdetrOutputPolicy, auto& tensor) {
     if constexpr (Role == RfdetrOutputRole::Masks) {
      if (!bound_call.include_masks) return;
     }
     if (const auto resolved = roles.index<Role>()) tensor = state.outputs.tensors[*resolved].narrow(0, static_cast<std::int64_t>(index), 1);
    });
    tensors.keypoints_per_class = state.output_contract.keypoints_per_class;
    auto selected = select_output_batch_fixed_size(tensors, region.height, region.width, static_cast<std::int64_t>(limit), bound_call.include_masks, state.postprocess.get(),
     annotation.proposals_xyxy.address != 0, annotation.ranking ? &*annotation.ranking : nullptr);
    if (annotation.ranking) {
     if (const auto& recipe = bound_owner.deployment()) annotation.ranking->precision = frameworks::reflection::enum_name(recipe->precision);
     annotation.ranking->admitted_masks = bound_owner.has_masks();
     annotation.ranking->admitted_keypoints = state.resolved_roles.index<RfdetrOutputRole::Keypoints>().has_value();
     annotation.ranking->provider = bound_owner.backend_name();
     annotation.ranking->input_scalar = c10::toString(torch_type(bound_owner.input_element_type()));
     annotation.ranking->input_resolution = bound_owner.static_resolution();
    }
    deliver_analysis_output(selected, *state.layout, annotation, bound_stream, *state.outputs.counts, index, defer_masks, bound_call.confidence_threshold, bound_call.readback);
    if (defer_masks) {
     RfdetrOutputSelection destination{
      .query_indices = {
       .device_data = selected.query_indices.data_ptr(),
       .capacity_bytes = static_cast<std::size_t>(selected.query_indices.numel() * selected.query_indices.element_size()),
       .shape = {.rank = 2U, .extents = {1, selected.query_indices.size(1)}},
       .element_type = runtime::RuntimeElementType::Int64
      },
     };
     if (selected.keypoints) {
      const auto& joints = *selected.keypoints;
      destination.keypoints = runtime::RuntimeTensorBuffer{
       .device_data = joints.data_ptr(),
       .capacity_bytes = joints.nbytes(),
       .shape = {.rank = 4U, .extents = {1, joints.size(1), joints.size(2), joints.size(3)}},
       .element_type = runtime::RuntimeElementType::Float32
      };
      destination.keypoint_counts = runtime::RuntimeTensorBuffer{
       .device_data = selected.keypoint_counts.data_ptr(),
       .capacity_bytes = selected.keypoint_counts.nbytes(),
       .shape = {.rank = 2U, .extents = {1, joints.size(1)}},
       .element_type = runtime::RuntimeElementType::Int32
      };
     }
     if (selected.mask_logits) {
      auto mask_buffer = state.buffers[*roles.index<RfdetrOutputRole::Masks>()];
      mask_buffer.device_data = selected.mask_logits->data_ptr();
      mask_buffer.shape.extents[0] = 1;
      mask_buffer.capacity_bytes = selected.mask_logits->numel() * selected.mask_logits->element_size();
      destination.mask_logits = mask_buffer;
     }
     auto& slot = state.outputs.selections[index];
     if (!slot || slot.use_count() != 1) slot = std::make_shared<PostprocessedSelection>();
     *slot = std::move(selected);
     destination.custody = slot;
     bound_call.selections[index] = std::move(destination);
    }
   }
  });
 },
  .timing = timing,
 };
 if (capture) {
  // Warm Run has established every binding and the geometry-specific scales.
  // Invoke the ordinary continuation synchronously. Only its recorded nodes,
  // output metadata and allocator pool escape the submission stack.
  const auto graph = std::make_shared<at::cuda::CUDAGraph>(true);
  state_->capturing = capture->scratch = graph;
  graph->capture_begin({}, cudaStreamCaptureModeThreadLocal);
  if (auto* activity = runtime::AnalysisActivity::current) ++activity->selection_pools;
  std::exception_ptr failed;
  try {
   continuation.Invoke(device(), stream());
  } catch (...) { failed = std::current_exception(); }
  std::exception_ptr ended;
  try {
   graph->capture_end();
  } catch (...) { ended = std::current_exception(); }
  runtime::finish_capture(failed, ended, rfdetr_physical_failure);
  capture->selection = reinterpret_cast<std::uintptr_t>(graph->raw_cuda_graph());
  if (!capture->selection) throw std::runtime_error("Live output capture returned no graph");
  return {};
 }
 // A receipt can outlive this wrapper. It also owns the postprocessing lane used by its continuation.
 return lane_->Run(input, state_->buffers, binding, purpose == runtime::RuntimeExecutionPurpose::Prime ? runtime::RuntimeContinuation{} : continuation, state_, rfdetr_physical_failure, purpose);
}
runtime::CapturedAnalysis RfdetrRuntimeBackend::Capture(const runtime::RuntimeTensorBuffer& input, runtime::AnalysisAnnotationStorage output, float threshold) {
 if (state_->installation->kind != InferenceArtifactKind::TensorRt) return {.refusal = "Execution requires TensorRT"};
 if (!state_->analysis_capacity.candidates) return {.refusal = "The admitted catalog has no selectable outputs"};
 if (!lane_->CapturedInference(input)) return {.refusal = "TensorRT declined capture or the engine lacks static bindings"};
 // A warm submission uses this exact private result slot. The active caller
 // holds it exclusively and has not yet published any frame.
 std::span annotations{&output, 1};
 auto warm = Run(input, annotations, {}, has_masks(), threshold);
 ReleaseAfterCompletion(std::move(warm));
 output.count.Reset();
 runtime::CapturedAnalysis captured{.inference = lane_->CapturedInference(input)};
 if (!captured.inference) return {.refusal = "TensorRT changed bindings during warmup"};
 reset_analysis_output(output, *state_->layout);
 try {
  static_cast<void>(Submit(input, annotations, {}, has_masks(), threshold, runtime::RuntimeExecutionPurpose::Inference, nullptr, &captured));
 } catch (...) {
  const auto error = std::current_exception();
  const auto status = rfdetr_physical_failure(error);
  const bool unsupported = status == cudaErrorStreamCaptureUnsupported && !frameworks::gpu::is_image_execution_failure(error);
  try {
   const auto pending = cudaGetLastError();
   if (pending != status && !(unsupported && pending == cudaErrorStreamCaptureInvalidated) && !(status == runtime::kRuntimeSuccess && pending == cudaErrorMemoryAllocation))
    runtime::CudaOperationError::Check(pending, "read selection capture failure");
   cudaStreamCaptureStatus phase{};
   const auto command = reinterpret_cast<cudaStream_t>(stream());
   runtime::CudaOperationError::Check(cudaStreamIsCapturing(command, &phase), "inspect Live selection capture");
   if (phase != cudaStreamCaptureStatusNone) throw runtime::CudaOperationError(cudaErrorStreamCaptureInvalidated, "unfinished Live selection capture");
   runtime::CudaOperationError::Check(cudaStreamSynchronize(command), "retire declined Live selection capture");
  } catch (...) { throw frameworks::gpu::ImageStreamExecutionFailure(error, std::current_exception()); }
  if (frameworks::gpu::is_image_execution_failure(error)) std::rethrow_exception(error);
  if (!unsupported && status != cudaSuccess) {
   // Preserve the originating exception, including Torch errors that the
   // generic media layer cannot classify on its own.
   throw frameworks::gpu::ImageStreamExecutionFailure(error, std::make_exception_ptr(runtime::CudaOperationError(status, "capture Live selection")));
  }
  state_->capturing.reset();
  if (!unsupported) {
   try {
    std::rethrow_exception(error);
   } catch (const c10::AcceleratorError& failure) {
    if (failure.get_error_code() == cudaErrorMemoryAllocation) throw runtime::CudaOperationError(cudaErrorMemoryAllocation, failure.what());
    throw;
   }
  }
  return {.refusal = "GPU selection capture rejected cudaErrorStreamCaptureUnsupported"};
 }
 state_->capturing.reset();
 captured.product = std::move(output);
 return captured;
}
void RfdetrRuntimeBackend::ReleaseAfterCompletion(runtime::RuntimeSubmission&& submission) { lane_->ReleaseAfterCompletion(std::move(submission)); }
runtime::RuntimeStatus RfdetrRuntimeBackend::Close() noexcept {
 const auto retirement_failure = [&] {
  const auto status = state_->retirement->fact().first_failure;
  return static_cast<runtime::RuntimeStatus>(status == cudaSuccess ? cudaErrorUnknown : status);
 };
 if (!state_->retirement->admission_open()) return retirement_failure();
 const auto status = lane_->Close();
 if (status != runtime::kRuntimeSuccess) return status;
 // The native lane is now closed to submissions. Serialize the remaining RF
 // cleanup, including synchronous reentry from a registered-page release.
 std::lock_guard lock(state_->cleanup_mutex);
 if (!state_->retirement->admission_open()) return retirement_failure();
 if (state_->cleanup == State::Cleanup::Releasing) return cudaErrorNotReady;
 if (state_->cleanup == State::Cleanup::Closed) return runtime::kRuntimeSuccess;
 state_->cleanup = State::Cleanup::Releasing;
 if (state_->outputs.counts) {
  const auto released = state_->outputs.counts->ReleaseSettled();
  if (!state_->retirement->admission_open() || (released != CUDA_SUCCESS && released != CUDA_ERROR_NOT_READY)) {
   state_->cleanup = State::Cleanup::Pending;
   return state_->retirement->admission_open() ? static_cast<runtime::RuntimeStatus>(released) : retirement_failure();
  }
 }
 std::ranges::fill(state_->buffers, runtime::RuntimeTensorBuffer{});
 state_->outputs = {};
 state_->postprocess.reset();
 state_->cleanup = State::Cleanup::Closed;
 return runtime::kRuntimeSuccess;
}
std::span<const RfdetrNamedOutputRole> RfdetrRuntimeBackend::output_roles() const noexcept { return state_->output_roles; }
std::shared_ptr<RfdetrRuntimeBackend> RfdetrRuntimeBackend::MakeLane(
 runtime::BorrowedCommandStream command_stream, std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner> retirement, std::stop_token stop) const {
 RequireSourcesUnchanged(stop);
 auto cloned = lane_->MakeLane(command_stream);
 std::shared_ptr<RfdetrRuntimeBackend> lane;
 try {
  lane.reset(new RfdetrRuntimeBackend(cloned, state_->installation, static_resolution_, maximum_detections_, state_->layout, state_->output_contract, state_->output_roles,
   retirement ? std::move(retirement) : state_->retirement, state_->operations));
  lane->RequireSourcesUnchanged(stop);
 } catch (...) {
  retire_failed_artifact(std::current_exception(), [&] {
   if (lane)
    close_runtime_backend(*lane, "retire stale RF-DETR lane");
   else if (auto status = cloned->Close(); status != runtime::kRuntimeSuccess)
    throw runtime::CudaOperationError(status, "retire refused RF-DETR clone");
  });
 }
 return lane;
}
std::shared_ptr<RfdetrRuntimeBackend> make_rfdetr_runtime_backend(const RfdetrRuntimeBackendOptions& options) {
 return install_rfdetr_runtime_backend(options.Resolve(), options.artifacts, options.lane);
}
std::shared_ptr<RfdetrRuntimeBackend> install_rfdetr_runtime_backend(const ResolvedInferenceArtifact& artifact, const ModelArtifactRequest& request, const RfdetrRuntimeLaneOptions& options) {
 if (options.stop.stop_requested()) throw RfdetrArtifactAdmissionCancelled{};
 if (!options.command_stream) throw std::invalid_argument("RF-DETR runtime command stream is invalid");
 if (artifact.kind == InferenceArtifactKind::Weights) throw std::invalid_argument("native RF-DETR weights use the core model execution path");
 auto retirement = options.retirement;
 if (!retirement) {
  // Alongside retained count pages, allow an ordinary submission and its transactional growth lease.
  const auto capacity = artifact.kind == InferenceArtifactKind::TensorRt && options.retained_count_slots
                         ? common::math::checked_add(options.retained_count_slots, 2U, "RF-DETR retained count capacity overflow")
                         : std::size_t{4U};
  retirement = std::make_shared<frameworks::gpu::TerminalCudaRetirementOwner>(capacity);
 }
 ArtifactEvidence selected = artifact.selection;
 std::optional<ArtifactDestination> observation;
 try {
  if (artifact.kind == InferenceArtifactKind::TensorRt && artifact.build_source && !options.save_compiled_model_path.empty())
   observation = ArtifactDestination::Observe(options.save_compiled_model_path, options.stop);
  if (!selected.proof) {
   try {
    selected.proof = std::make_shared<const ClassArtifactAdmission>(artifact.path, request.class_layout_path, nullptr, options.stop);
   } catch (const ArtifactPublicationCancelled&) { throw; } catch (const std::runtime_error& error) {
    throw RfdetrArtifactAdmissionFailure(error.what());
   }
  } else if (!selected.BindSelection(artifact.path, request.class_layout_path, options.stop))
   throw std::runtime_error("runtime admission does not match selected artifact");
  selected.RequireNamedSourcesUnchanged(options.stop);
 } catch (const ArtifactPublicationCancelled&) { throw RfdetrArtifactAdmissionCancelled{}; }
 std::unique_ptr<DeploymentGraph> graph;
 if (artifact.deployment) {
  if (artifact.input_kind() == InferenceArtifactKind::TensorRt) throw std::invalid_argument("a serialized TensorRT engine cannot be reconverted");
  ExportOnnxRequest conversion;
  static_cast<ModelArtifactRequest&>(conversion) = select_inference_artifact(request, artifact);
  conversion.device_id = options.device;
  conversion.deployment = *artifact.deployment;
  graph = DeploymentGraph::FromModel(conversion, selected, options.command_stream, options.stop);
 } else if (artifact.build_source) {
  graph = std::make_unique<DeploymentGraph>(artifact.path, selected, std::nullopt, options.stop);
 }
 auto installed = std::make_shared<RfdetrRuntimeBackend::Installation>();
 installed->kind = artifact.kind;
 installed->selection_method = options.selection_method;
 installed->evidence = graph ? graph->SourceEvidence() : std::move(selected);
 std::shared_ptr<RfdetrRuntimeBackend> result;
 const auto install = [&](const std::shared_ptr<runtime::RuntimeBackend>& lane, const ModelInfo& info) {
  validate_static_resolution(lane->model_info(), options.static_resolution);
  auto layout = std::make_shared<const ResolvedClassLayout>(installed->evidence.proof->Resolve(info.num_classes, info.class_layout, options.stop));
  installed->deployment = info.deployment;
  const auto resolution = static_cast<std::uint32_t>(lane->model_info().input.shape.extents[2]);
  result.reset(new RfdetrRuntimeBackend(
   lane, installed, resolution, options.maximum_detections, std::move(layout), *info.output_contract, rfdetr_output_roles(info), retirement, options.registered_host_operations));
 };
 std::shared_ptr<runtime::RuntimeBackend> lane;
 try {
  if (artifact.kind == InferenceArtifactKind::TensorRt && graph) {
   std::shared_ptr<const ClassArtifactAdmission> named;
   lane = graph->Compile(options.save_compiled_model_path, options.device, options.command_stream, options.static_resolution, {}, options.stop, options.artifact_published, install, {},
    std::move(observation), options.save_compiled_model_path.empty() ? nullptr : &named);
   if (named) {
    ArtifactEvidence engine{std::move(named)};
    engine.RetainSource(std::move(installed->evidence));
    installed->evidence = std::move(engine);
   }
  } else {
   if (!options.save_compiled_model_path.empty()) throw std::invalid_argument("saving an engine requires an ONNX build");
   auto path = artifact.path;
   const bool onnx = artifact.kind == InferenceArtifactKind::Onnx;
   InspectedOnnxArtifact inspected;
   if (graph) {
    installed->storage = std::make_unique<common::io::StagingDirectory>(std::filesystem::temp_directory_path() / "model.onnx", ".", ".inference-XXXXXX", "stage inference ONNX");
    path = installed->storage->path() / "model.onnx";
    ClassArtifactPublication::InstalledBundle bundle;
    graph->Publish(path, options.device, options.command_stream, options.stop, {}, {}, &bundle);
    ArtifactEvidence named{std::move(bundle).Admit(path, options.stop)};
    named.RetainSource(std::move(installed->evidence));
    installed->evidence = std::move(named);
    // Published deployment graphs are self-contained. Pin the exact generation
    // before reading ORT's immutable input and use the verified prepared roles.
    auto bytes = std::make_shared<std::string>();
    const auto& snapshot = installed->evidence.proof->file()->snapshot;
    static_cast<void>(common::io::FileSnapshot::ReadContents(path, *bytes, snapshot.bytes, &snapshot));
    inspected.model = graph->prepared_model();
    inspected.parser_input = std::move(bytes);
   } else if (onnx) {
    inspected = inspect_onnx_artifact(installed->evidence.proof, options.stop, true);
    installed->evidence.RetainSource(std::move(inspected.evidence));
   }
   installed->evidence.RequireNamedSourcesUnchanged(options.stop);
   const auto& proof = installed->evidence.proof;
   lane = runtime::make_runtime_backend(
    {.kind = onnx ? runtime::RuntimeBackendKind::Onnx : runtime::RuntimeBackendKind::TensorRt,
     .model_path = path,
     .device = options.device,
     .command_stream = options.command_stream,
     .onnx_bytes = std::move(inspected.parser_input),
     .serialized_engine_file = onnx ? nullptr : proof->file()});
   if (options.stop.stop_requested()) throw ArtifactPublicationCancelled{};
   auto info = project_runtime_model(lane->model_info(), artifact.backend_name());
   info.output_contract = onnx ? inspected.model.output_contract : proof->output_contract();
   info.class_layout = inspected.model.class_layout;
   info.deployment = onnx ? inspected.model.deployment : proof->deployment();
   apply_rfdetr_output_roles(info, onnx ? rfdetr_output_roles(inspected.model) : proof->output_roles());
   static_cast<void>(validate_rfdetr_output_layout(info));
   install(lane, info);
  }
  result->RequireSourcesUnchanged(options.stop);
 } catch (...) {
  retire_failed_artifact(std::current_exception(), [&] {
   if (result)
    close_runtime_backend(*result, "retire refused RF-DETR model");
   else if (lane) {
    if (const auto status = lane->Close(); status != runtime::kRuntimeSuccess) throw runtime::CudaOperationError(status, "retire refused RF-DETR runtime");
   }
  });
 }
 return result;
}
std::vector<std::shared_ptr<RfdetrRuntimeBackend>> make_rfdetr_runtime_backend_lanes(const RfdetrRuntimeBackendOptions& options, std::span<const runtime::BorrowedCommandStream> streams) {
 if (streams.empty()) { throw std::invalid_argument("RF-DETR runtime lane count must be positive"); }
 auto first_options = options;
 first_options.lane.command_stream = streams.front();
 std::vector<std::shared_ptr<RfdetrRuntimeBackend>> lanes;
 lanes.reserve(streams.size());
 auto first = make_rfdetr_runtime_backend(first_options);
 lanes.push_back(first);
 try {
  for (std::size_t index = 1; index < streams.size(); ++index) lanes.push_back(first->MakeLane(streams[index], {}, options.lane.stop));
  first->RequireSourcesUnchanged(options.lane.stop);
 } catch (...) {
  retire_failed_artifact(std::current_exception(), [&] {
   runtime::RuntimeStatus status = runtime::kRuntimeSuccess;
   for (const auto& lane : lanes) {
    const auto closed = lane->Close();
    if (status == runtime::kRuntimeSuccess) status = closed;
   }
   if (status != runtime::kRuntimeSuccess) throw runtime::CudaOperationError(status, "retire incomplete RF-DETR lane pool");
  });
 }
 return lanes;
}
ModelInfo inspect_tensorrt_model(const ModelArtifactRequest& artifacts, const int device_id, std::stop_token stop, std::shared_ptr<const ClassArtifactAdmission> admission) {
 if (stop.stop_requested()) throw ArtifactPublicationCancelled{};
 if (artifacts.selected_input_count() != 1U || artifacts.tensorrt_path.empty() || device_id < 0) {
  throw std::invalid_argument(
   "RF-DETR TensorRT inspection requires one engine and a valid "
   "device");
 }
 const auto stream = mmltk::backend::ml::cuda::current_torch_cuda_stream(device_id);
 auto backend = make_rfdetr_runtime_backend({
  .artifacts = artifacts,
  .backend = InferenceArtifactKind::TensorRt,
  .selection = {std::move(admission)},
  .lane = {.device = device_id, .command_stream = {.native_handle = stream, .valid = true}, .stop = stop},
 });
 ModelInfo info;
 try {
  info = project_runtime_model(backend->model_info(), backend->backend_name());
  info.output_contract = backend->output_contract();
  apply_rfdetr_output_roles(info, backend->output_roles());
  static_cast<void>(validate_rfdetr_output_layout(info));
  info.class_layout = backend->class_layout()->record();
  info.deployment = backend->deployment();
 } catch (...) {
  close_runtime_backend(*backend, "RF-DETR TensorRT inspection close");
  throw;
 }
 close_runtime_backend(*backend, "RF-DETR TensorRT inspection close");
 return info;
}
}  // namespace mmltk::backend::models::rfdetr
