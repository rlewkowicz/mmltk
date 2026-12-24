#include "native_inference_lane.h"
#include "analysis_delivery.h"
#include "prediction_capacity.h"
#include "prediction_count.h"
#include "src/backend/models/rfdetr/contract/workflow_requests.h"
#include "src/backend/models/rfdetr/core/class_artifact.h"
#include "src/backend/models/rfdetr/core/detection_types.h"
#include "src/backend/models/rfdetr/core/execution_precision.h"
#include "src/backend/models/rfdetr/core/model.h"
#include "src/backend/models/rfdetr/core/model_state.h"
#include "src/common/math/checked_arithmetic.h"
#include <cuda_runtime_api.h>
#include <algorithm>
#include <utility>
import mmltk.backend.ml.cuda.torch_scope;
namespace mmltk::backend::models::rfdetr {
namespace runtime = mmltk::backend::ml::runtime;
namespace torch_cuda = mmltk::backend::ml::cuda;
struct NativeInferenceLane::State {
 int device;
 runtime::BorrowedCommandStream stream;
 std::shared_ptr<frameworks::gpu::TerminalCudaRetirementOwner> retirement;
 frameworks::gpu::PinnedHostBuffer::Operations operations;
 std::shared_ptr<const ClassArtifactAdmission> admission;
 ResolvedModelArtifacts artifacts;
 NativeInferenceOptions options{};
 at::ScalarType input_type = at::kFloat;
 torch_cuda::TorchCudaPrecision precision = torch_cuda::TorchCudaPrecision::Float32;
 runtime::AnalysisOutputCapacity capacity;
 std::shared_ptr<NativeRfDetrModel> model;
 std::unique_ptr<PostprocessLane> postprocess;
 std::shared_ptr<PredictionCountStorage> counts;
 torch::Tensor nested_mask;
 void PreparePostprocess() {
  postprocess = std::make_unique<PostprocessLane>(model->class_layout(), options.selection_method);
  postprocess->Prepare(torch::Device(torch::kCUDA, static_cast<c10::DeviceIndex>(device)));
 }
 void Execute(
  const torch::Tensor& input, std::span<runtime::AnalysisAnnotationStorage> planes, std::span<PostprocessedSelection> selections, bool masks, float threshold, runtime::DetectorExecution* timing) {
  if (!nested_mask.defined() || nested_mask.size(0) != input.size(0)) nested_mask = torch::zeros({input.size(0), input.size(2), input.size(3)}, input.options().dtype(torch::kBool));
  const bool request_masks = capacity.candidates && masks && (!selections.empty() || std::ranges::any_of(planes, [](const auto& output) { return output.masks.address != 0; }));
  if (timing) runtime::DetectorExecution::Stamp(stream.native_handle, timing->begin_ns);
  const auto outputs = model->forward(NestedTensor{input, nested_mask}, request_masks, ModelOutputSelection::Final);
  if (timing) runtime::DetectorExecution::Stamp(stream.native_handle, timing->end_ns);
  assert_inference_output_dtype(outputs.main, input_type, "native RF-DETR inference");
  if (capacity.candidates) PredictionCountStorage::Prepare(counts, planes.size(), device, retirement, operations);
  const auto& layout = *model->class_layout();
  for (std::size_t index = 0; index < planes.size(); ++index) {
   auto& output = planes[index];
   const auto limit = std::min<std::size_t>(capacity.candidates, output.value_capacity);
   prepare_analysis_output(output, layout, limit);
   if (!limit) {
    if (!selections.empty()) selections[index] = {};
    continue;
   }
   const auto row = static_cast<std::int64_t>(index);
   const bool select_masks = request_masks && (!selections.empty() || output.masks.address);
   const auto tensors = RfdetrOutputProjection::batch_view(outputs.main, RfdetrOutputProjection::BatchSlice{row, 1}, select_masks, artifacts.config.keypoints_per_class);
   auto selected = select_output_batch_fixed_size(tensors, output.source_region.height, output.source_region.width, static_cast<std::int64_t>(limit), select_masks, postprocess.get(),
    output.proposals_xyxy.address != 0, output.ranking ? &*output.ranking : nullptr);
   if (output.ranking) {
    output.ranking->precision = frameworks::reflection::enum_name(options.precision);
    output.ranking->admitted_masks = artifacts.config.has_masks();
    output.ranking->admitted_keypoints = artifacts.config.has_keypoints();
    output.ranking->provider = inference_backend_spelling(InferenceArtifactKind::Weights);
    output.ranking->input_scalar = c10::toString(input.scalar_type());
    output.ranking->input_resolution = static_cast<std::uint32_t>(input.size(2));
   }
   deliver_analysis_output(selected, layout, output, stream, *counts, index, !selections.empty(), threshold);
   if (!selections.empty()) selections[index] = std::move(selected);
  }
 }
};
NativeInferenceLane::NativeInferenceLane(int device, runtime::BorrowedCommandStream stream, std::shared_ptr<frameworks::gpu::TerminalCudaRetirementOwner> retirement,
 frameworks::gpu::PinnedHostBuffer::Operations operations, std::shared_ptr<const ClassArtifactAdmission> admission)
    : state_(std::make_unique<State>(device, stream, std::move(retirement), operations, std::move(admission))) {}
NativeInferenceLane::~NativeInferenceLane() = default;
void NativeInferenceLane::Initialize(const std::filesystem::path& weights, const ModelArtifactRequest& request, NativeInferenceOptions options, std::stop_token stop) {
 auto& state = *state_;
 if (options.maximum_detections) validate_prediction_candidates(options.maximum_detections);
 auto resolved = resolve_model_state(weights, request.preset_name, request.resolution, request.class_layout_path, state.admission, stop);
 state.admission = std::move(resolved.model_state.class_artifact);
 state.artifacts = std::move(resolved.artifacts);
 const auto& config = state.artifacts.config;
 if (!options.maximum_detections) options.maximum_detections = config.num_select;
 state.options = options;
 const auto capacity = PredictionCapacity::Resolve(options.maximum_detections, 1, config.num_queries, config.num_classes, config.resolution, config.resolution, false);
 state.model = std::make_shared<NativeRfDetrModel>(config, state.artifacts.class_layout);
 state.PreparePostprocess();
 auto& model = *state.model;
 model.commit_normalized_state(model.stage_normalized_state(resolved.model_state.entries(), detail::NormalizedModelStateAdmission::RequiredCore));
 model.to(torch::Device(torch::kCUDA, static_cast<c10::DeviceIndex>(state.device)));
 model.eval();
 model.freeze_inference_weights();
 model.optimize_for_inference(mmltk::common::math::checked_cast<int>(options.batch_size, "native inference batch exceeds supported compilation range"), false, options.compilation_mode);
 state.input_type = resolve_cuda_precision(options.precision, state.device);
 switch (options.precision) {
  case ComputePrecision::Float32: state.precision = torch_cuda::TorchCudaPrecision::Float32; break;
  case ComputePrecision::Float16: state.precision = torch_cuda::TorchCudaPrecision::Float16; break;
  case ComputePrecision::BFloat16: state.precision = torch_cuda::TorchCudaPrecision::BFloat16; break;
 }
 const auto mask = config.has_masks() ? static_cast<std::uint32_t>(config.resolution / kSegmentationMaskDownsample) : 0U;
 const auto& joints = config.keypoints_per_class;
 state.capacity = {
  model.class_layout()->eligible_count() ? static_cast<std::uint32_t>(capacity.candidates) : 0U, joints.empty() ? 0U : static_cast<std::uint32_t>(*std::ranges::max_element(joints)), mask, mask,
  state.input_type == at::kHalf ? runtime::AnalysisElementType::Float16 : runtime::AnalysisElementType::Float32
 };
}
void NativeInferenceLane::Clone(const NativeInferenceLane& source) {
 auto& state = *state_;
 state.admission = source.state_->admission;
 state.artifacts = source.state_->artifacts;
 state.options = source.state_->options;
 state.precision = source.state_->precision;
 state.input_type = source.state_->input_type;
 state.capacity = source.state_->capacity;
 state.model = source.state_->model->make_inference_clone(static_cast<std::int32_t>(state.options.batch_size), state.options.compilation_mode);
 state.PreparePostprocess();
}
const ResolvedModelArtifacts& NativeInferenceLane::artifacts() const noexcept { return state_->artifacts; }
const std::shared_ptr<const ClassArtifactAdmission>& NativeInferenceLane::class_artifact() const noexcept { return state_->admission; }
const std::shared_ptr<const ResolvedClassLayout>& NativeInferenceLane::class_layout() const noexcept { return state_->model->class_layout(); }
runtime::AnalysisOutputCapacity NativeInferenceLane::analysis_capacity() const noexcept { return state_->capacity; }
std::size_t NativeInferenceLane::candidate_count() const noexcept { return state_->options.maximum_detections; }
c10::ScalarType NativeInferenceLane::input_type() const noexcept { return state_->input_type; }
void NativeInferenceLane::Run(
 const at::Tensor& input, std::span<runtime::AnalysisAnnotationStorage> planes, std::span<PostprocessedSelection> selections, bool masks, float threshold, runtime::DetectorExecution* timing) {
 struct Call {
  State& state;
  const at::Tensor& input;
  std::span<runtime::AnalysisAnnotationStorage> planes;
  std::span<PostprocessedSelection> selections;
  bool masks;
  float threshold;
  runtime::DetectorExecution* timing;
 } call{*state_, input, planes, selections, masks, threshold, timing};
 torch_cuda::run_with_torch_cuda_scope(
  {.device = state_->device, .stream = state_->stream.native_handle, .inference_mode = true, .autocast = state_->input_type != at::kFloat, .precision = state_->precision}, &call, [](void* opaque) {
  auto& c = *static_cast<Call*>(opaque);
  c.state.Execute(c.input, c.planes, c.selections, c.masks, c.threshold, c.timing);
 });
}
runtime::RuntimeStatus NativeInferenceLane::Close() noexcept {
 auto& state = *state_;
 if (!state.model) return runtime::kRuntimeSuccess;
 if (const auto selected = cudaSetDevice(state.device); selected != cudaSuccess) return selected;
 if (const auto settled = cudaStreamSynchronize(reinterpret_cast<cudaStream_t>(state.stream.native_handle)); settled != cudaSuccess) return settled;
 if (state.counts) {
  const auto status = state.counts->ReleaseSettled();
  if (status != CUDA_SUCCESS && status != CUDA_ERROR_NOT_READY) return static_cast<runtime::RuntimeStatus>(status);
  state.counts.reset();
 }
 state.nested_mask = torch::Tensor{};
 state.postprocess.reset();
 state.model.reset();
 return runtime::kRuntimeSuccess;
}
}  // namespace mmltk::backend::models::rfdetr
