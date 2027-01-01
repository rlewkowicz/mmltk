#include "native_inference_lane.h"
#include "analysis/analysis_delivery.h"
#include "prediction/prediction_capacity.h"
#include "prediction/prediction_count.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "backend/models/rfdetr/contract/class_layout.h"
#include "backend/models/rfdetr/contract/workflow_requests.h"
#include "backend/models/rfdetr/core/class_artifact.h"
#include "backend/models/rfdetr/core/detection_types.h"
#include "backend/models/rfdetr/core/execution_precision.h"
#include "backend/models/rfdetr/core/model.h"
#include "backend/models/rfdetr/core/model_state.h"
#include "common/math/checked_arithmetic.h"
#include <cuda_runtime_api.h>
#include <algorithm>
#include <functional>
#include <utility>
import mmltk.backend.ml.cuda.torch_scope;

namespace mmltk::backend::models::rfdetr {
/// Analysis storage and receipt types used by the native execution path.
namespace runtime = mmltk::backend::ml::runtime;
/// Torch CUDA helpers for native model execution.
namespace torch_cuda = mmltk::backend::ml::cuda;

/// Owns native model state and reusable result storage for one stream.
struct NativeInferenceLane::State {
  /// CUDA ordinal for lane allocations and execution.
  int device;
  /// Borrowed stream on which native inference work is ordered.
  runtime::BorrowedCommandStream stream;
  /// Terminal authority for resources that cannot be safely released.
  std::shared_ptr<frameworks::gpu::TerminalCudaRetirementOwner> retirement;
  /// Registered host memory policy used for result counts.
  frameworks::gpu::PinnedHostBuffer::Operations operations;
  /// Shared proof identifying the admitted weight and class artifacts.
  std::shared_ptr<const ClassArtifactAdmission> admission;
  /// Loaded model configuration and resolved weight selection.
  ResolvedModelArtifacts artifacts;
  /// Fixed candidate, batch and numerical execution choices.
  NativeInferenceOptions options{};
  /// Resolved native precision used for autocast and output dtype checks.
  at::ScalarType input_type = at::kFloat;
  /// Validated per-image detection and optional product limits.
  runtime::AnalysisOutputCapacity capacity;
  /// Native RF-DETR instance installed in this lane.
  std::shared_ptr<NativeRfDetrModel> model;
  /// Lane-local selection and postprocessing workspace.
  std::unique_ptr<PostprocessLane> postprocess;
  /// Registered scalar readback batch retained for count borrowers.
  std::shared_ptr<PredictionCountStorage> counts;
  /// Reusable all-valid spatial mask paired with the input batch.
  torch::Tensor nested_mask;
  /// Detects reentrant close while registered count storage is being released.
  bool releasing = false;

  /// Prepares a postprocessing lane from the model's class layout on the selected CUDA device.
  void PreparePostprocess() {
    postprocess =
        std::make_unique<PostprocessLane>(model->class_layout(), options.selection_method);
    postprocess->Prepare(torch::Device(torch::kCUDA, static_cast<c10::DeviceIndex>(device)));
  }

  /// Runs final-head inference, enabling mask computation only for eligible demand, then delivers
  /// selected results.
  void Execute(const torch::Tensor& input, std::span<runtime::AnalysisAnnotationStorage> planes,
               std::span<PostprocessedSelection> selections, bool masks, float threshold,
               runtime::DetectorExecution* timing) {
    if (!nested_mask.defined() || nested_mask.size(0) != input.size(0))
      nested_mask = torch::zeros({input.size(0), input.size(2), input.size(3)},
                                 input.options().dtype(torch::kBool));
    const bool request_masks =
        capacity.candidates && masks &&
        (!selections.empty() ||
         std::ranges::any_of(planes, [](const auto& output) { return output.masks.address != 0; }));
    if (timing)
      runtime::DetectorExecution::Stamp(stream.native_handle, timing->begin_ns);
    const auto outputs = model->forward(NestedTensor{input, nested_mask}, request_masks,
                                        ModelOutputSelection::Final);
    if (timing)
      runtime::DetectorExecution::Stamp(stream.native_handle, timing->end_ns);
    assert_inference_output_dtype(outputs.main, input_type, "native RF-DETR inference");
    if (capacity.candidates)
      PredictionCountStorage::Prepare(counts, planes.size(), device, retirement, operations);
    const auto& layout = *model->class_layout();
    for (std::size_t index = 0; index < planes.size(); ++index) {
      auto& output = planes[index];
      const auto limit = std::min<std::size_t>(capacity.candidates, output.value_capacity);
      prepare_analysis_output(output, layout, limit);
      if (!limit) {
        if (!selections.empty())
          selections[index] = {};
        continue;
      }
      const auto row = static_cast<std::int64_t>(index);
      const bool select_masks = request_masks && (!selections.empty() || output.masks.address);
      const auto tensors = RfdetrOutputProjection::batch_view(
          outputs.main, RfdetrOutputProjection::BatchSlice{row, 1}, select_masks,
          artifacts.config.keypoints_per_class);
      auto selected = select_and_deliver_analysis(
          tensors, limit, select_masks, *postprocess, layout, output, stream, *counts, index,
          !selections.empty(), threshold, [&](auto& ranking) {
            describe_analysis_source(ranking,
                                     inference_backend_spelling(InferenceArtifactKind::Weights),
                                     input.scalar_type(), static_cast<std::uint32_t>(input.size(2)),
                                     artifacts.config.has_masks(), artifacts.config.has_keypoints(),
                                     frameworks::reflection::enum_name(options.precision));
          });
      if (!selections.empty())
        selections[index] = std::move(selected);
    }
  }
};

NativeInferenceLane::NativeInferenceLane(
    int device, runtime::BorrowedCommandStream stream,
    std::shared_ptr<frameworks::gpu::TerminalCudaRetirementOwner> retirement,
    frameworks::gpu::PinnedHostBuffer::Operations operations,
    std::shared_ptr<const ClassArtifactAdmission> admission)
    : state_(std::make_unique<State>(device, stream, std::move(retirement), operations,
                                     std::move(admission))) {
}

NativeInferenceLane::~NativeInferenceLane() = default;

void NativeInferenceLane::Initialize(const std::filesystem::path& weights,
                                     const ModelArtifactRequest& request,
                                     NativeInferenceOptions options, std::stop_token stop) {
  auto& state = *state_;
  if (options.maximum_detections)
    validate_prediction_candidates(options.maximum_detections);
  auto resolved = resolve_model_state(weights, request.preset_name, request.resolution,
                                      request.class_layout_path, state.admission, stop);
  state.admission = std::move(resolved.model_state.class_artifact);
  state.artifacts = std::move(resolved.artifacts);
  const auto& config = state.artifacts.config;
  if (!options.maximum_detections)
    options.maximum_detections = config.num_select;
  state.options = options;
  const auto& slots = state.artifacts.class_layout.slots;
  const auto eligible =
      slots.empty() ? config.num_classes : std::ranges::count_if(slots, &ModelClassSlot::eligible);
  const auto capacity = PredictionCapacity::Analysis(options.maximum_detections, config.num_queries,
                                                     config.num_classes, config.resolution,
                                                     eligible, config.keypoints_per_class);
  state.model = std::make_shared<NativeRfDetrModel>(config, state.artifacts.class_layout);
  state.PreparePostprocess();
  auto& model = *state.model;
  model.load_required_core(
      resolved.model_state.entries(),
      torch::Device(torch::kCUDA, static_cast<c10::DeviceIndex>(state.device)));
  model.eval();
  model.freeze_inference_weights();
  model.optimize_for_inference(
      mmltk::common::math::checked_cast<int>(
          options.batch_size, "native inference batch exceeds supported compilation range"),
      false, options.compilation_mode);
  state.input_type = resolve_cuda_precision(options.precision, state.device);
  const auto mask =
      config.has_masks()
          ? static_cast<std::uint32_t>(config.resolution / kSegmentationMaskDownsample)
          : 0U;
  state.capacity = capacity;
  state.capacity.mask_width = state.capacity.mask_height = mask;
  state.capacity.mask_type = state.input_type == at::kHalf ? runtime::AnalysisElementType::Float16
                                                           : runtime::AnalysisElementType::Float32;
}

void NativeInferenceLane::Clone(const NativeInferenceLane& source) {
  auto& state = *state_;
  state.admission = source.state_->admission;
  state.artifacts = source.state_->artifacts;
  state.options = source.state_->options;
  state.input_type = source.state_->input_type;
  state.capacity = source.state_->capacity;
  state.model = source.state_->model->make_inference_clone(
      static_cast<std::int32_t>(state.options.batch_size), state.options.compilation_mode);
  state.PreparePostprocess();
}

const ResolvedModelArtifacts& NativeInferenceLane::artifacts() const noexcept {
  return state_->artifacts;
}

const std::shared_ptr<const ClassArtifactAdmission>& NativeInferenceLane::class_artifact()
    const noexcept {
  return state_->admission;
}

const std::shared_ptr<const ResolvedClassLayout>& NativeInferenceLane::class_layout()
    const noexcept {
  return state_->model->class_layout();
}

runtime::AnalysisOutputCapacity NativeInferenceLane::analysis_capacity() const noexcept {
  return state_->capacity;
}

std::size_t NativeInferenceLane::candidate_count() const noexcept {
  return state_->options.maximum_detections;
}

c10::ScalarType NativeInferenceLane::input_type() const noexcept {
  return state_->input_type;
}

void NativeInferenceLane::Run(const at::Tensor& input,
                              std::span<runtime::AnalysisAnnotationStorage> planes,
                              std::span<PostprocessedSelection> selections, bool masks,
                              float threshold, runtime::DetectorExecution* timing) {
  torch_cuda::run_with_torch_cuda_scope(
      {.device = state_->device,
       .stream = state_->stream.native_handle,
       .inference_mode = true,
       .autocast = state_->input_type != at::kFloat,
       .precision = state_->input_type},
      [&] { state_->Execute(input, planes, selections, masks, threshold, timing); });
}

runtime::RuntimeStatus NativeInferenceLane::Close() noexcept {
  auto& state = *state_;
  if (!state.model)
    return runtime::kRuntimeSuccess;
  if (state.releasing)
    return cudaErrorNotReady;
  if (const auto selected = cudaSetDevice(state.device); selected != cudaSuccess)
    return selected;
  if (const auto settled =
          cudaStreamSynchronize(reinterpret_cast<cudaStream_t>(state.stream.native_handle));
      settled != cudaSuccess)
    return settled;
  state.releasing = true;
  const auto released = PredictionCountStorage::ReleaseOwner(state.counts, state.retirement.get());
  state.releasing = false;
  if (released != runtime::kRuntimeSuccess)
    return released;
  state.nested_mask = torch::Tensor{};
  state.postprocess.reset();
  state.model.reset();
  return runtime::kRuntimeSuccess;
}
}  // namespace mmltk::backend::models::rfdetr
