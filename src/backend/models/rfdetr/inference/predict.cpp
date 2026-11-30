module;
#include <c10/cuda/CUDAGuard.h>
#include <ATen/cuda/CUDAContext.h>
#include "src/backend/models/rfdetr/core/evaluator.h"
#include "src/backend/models/rfdetr/core/class_artifact.h"
#include "src/backend/models/rfdetr/core/detail/class_artifact_files.h"
#include "src/frameworks/gpu/cuda/cuda_context_scope.h"
#include "src/backend/ml/cuda/numa_host_tensor.h"
#include "src/backend/ml/cuda/torch_cuda_utils.h"
#include <cuda_runtime.h>
#include <c10/cuda/CUDAStream.h>
#include "src/common/system/execution_policy.h"
#include "src/common/math/checked_arithmetic.h"
#include "src/frameworks/gpu/cuda/device_execution.h"
#include "src/frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "dataset_batch_lease.h"
#include "src/backend/models/rfdetr/core/inference_lanes.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <unistd.h>
#include <atomic>
#include <iostream>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
#include "src/backend/models/rfdetr/core/detection_types.h"
#include "src/backend/models/rfdetr/core/sample_output.h"
#include "src/backend/models/rfdetr/core/execution_precision.h"
#include "src/backend/models/rfdetr/core/model.h"
#include "src/backend/models/rfdetr/core/postprocess.h"
#include "src/backend/models/rfdetr/core/keypoint_layout.h"
#include "src/backend/ml/torch/scalar_type.h"
#include "src/backend/data/loading/dataset_loader.h"
#include "src/backend/imaging/resample/image_resize.h"
#include "src/backend/ml/runtime/analysis_storage.h"
#include "src/backend/ml/runtime/backend_factory.h"
#include "src/backend/ml/runtime/tensorrt_runtime.h"
#include "src/backend/models/rfdetr/contract/artifacts.h"
#include "src/backend/models/rfdetr/contract/workflow_requests.h"
#include "src/backend/models/rfdetr/core/evaluation.h"
#include "src/backend/models/rfdetr/core/detail/mask_pack_cuda.h"
#include "src/backend/models/rfdetr/inference/prediction_delivery.h"
#include "src/backend/models/rfdetr/core/model_info.h"
#include "src/backend/models/rfdetr/core/model_state.h"
#include "stb_image.h"
#include "src/backend/models/rfdetr/core/gpu_batch_preprocessor.h"
#include "src/backend/models/rfdetr/core/execution_precision.h"
#include "prediction_capacity.h"
#include "keypoint_delivery.h"
#include "prediction_count.h"
#include "src/backend/models/rfdetr/contract/prediction_limits.h"
#include "prediction_raw_preparation.h"
#include "src/backend/media/video/video_file_source.h"
#include <ATen/ops/upsample_bilinear2d.h>
#include <ATen/ops/index_select.h>
#include <torch/types.h>
#include <torch/serialize.h>
#include "src/backend/models/rfdetr/core/runtime.h"
module mmltk.backend.models.rfdetr.inference.prediction;
// CLEANUP-IGNORE: This inference implementation imports the concrete owners used by its typed prediction boundary.
import mmltk.backend.ml.cuda.torch_scope;
import mmltk.backend.models.rfdetr.core.dataset_limit_resolution;
import mmltk.backend.models.rfdetr.inference.loader;
namespace mmltk::backend::models::rfdetr {
namespace runtime = mmltk::backend::ml::runtime;
namespace torch_cuda = mmltk::backend::ml::cuda;
namespace {
void finish_prediction_run(PredictionRunResult& result, const std::chrono::steady_clock::time_point started) noexcept {
 const auto seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
 result.timing = {
  .seconds = seconds,
  .img_per_s = seconds > 0.0 ? static_cast<double>(result.processed_images) / seconds : 0.0,
  .images = result.processed_images,
 };
}
[[nodiscard]] const char* predict_source_kind_name(const PredictSourceKind kind) {
 switch (kind) {
  case PredictSourceKind::CompiledDataset: return "compiled_dataset";
  case PredictSourceKind::ImageFiles: return "image_files";
  case PredictSourceKind::VideoFile: return "video_file";
 }
 throw std::invalid_argument("invalid RF-DETR prediction source kind");
}
[[nodiscard]] std::string encode_mask_rle(const EncodedMask& mask) {
 std::string encoded;
 if (mask.runs.size() > kMaximumPredictionMaskRuns) throw std::invalid_argument("RF-DETR RLE text exceeds supported capacity");
 encoded.reserve(mask.runs.size() * 22U);
 for (std::size_t index = 0U; index < mask.runs.size(); ++index) {
  if (index != 0U) { encoded.push_back(' '); }
  encoded += std::to_string(mask.runs[index].first);
  encoded.push_back(':');
  encoded += std::to_string(mask.runs[index].second);
 }
 return encoded;
}
[[nodiscard]] nlohmann::json prediction_record_json(const PredictionRecord& record, const mmltk::backend::data::catalog::ClassCatalog* catalog) {
 const auto class_names = catalog ? catalog->names() : std::span<const std::string>{};
 nlohmann::json detections = nlohmann::json::array();
 for (const Prediction& prediction : record.detections) {
  const int class_index = prediction.class_reference;
  std::string label = std::to_string(prediction.class_reference);
  if (prediction.class_domain == mmltk::backend::data::catalog::ClassReferenceDomain::Foreground && class_index >= 0 && static_cast<std::size_t>(class_index) < class_names.size()) {
   label = class_names[static_cast<std::size_t>(class_index)];
  }
  nlohmann::json detection = {
   {"label", std::move(label)},
   {"score", prediction.score},
   {"xyxy", prediction.bbox_xyxy},
  };
  if (!prediction.keypoints.empty()) {
   if (!catalog || prediction.class_domain != mmltk::backend::data::catalog::ClassReferenceDomain::Foreground) throw std::invalid_argument("named keypoint JSON requires a semantic catalog");
   const auto& schema = catalog->keypoints(prediction.class_reference);
   if (schema.names.size() != prediction.keypoints.size()) throw std::invalid_argument("keypoint JSON schema disagrees with prediction");
   const auto& transform = record.original_transform;
   detection["keypoint_space"] = "original_image_pixels";
   auto& joints = detection["keypoints"] = nlohmann::json::array();
   for (std::size_t index = 0; index < prediction.keypoints.size(); ++index) {
    const auto point = map_prediction_keypoint(prediction.keypoints[index], transform[0], transform[1], transform[2], transform[3]);
    joints.push_back(
     {{"name", schema.names[index]}, {"xy", {point.x, point.y}}, {"confidence", point.confidence}, {"precision_cholesky", point.precision_cholesky}, {"covariance", keypoint_covariance(point)}});
   }
  }
  if (prediction.has_mask) { detection["mask_rle"] = encode_mask_rle(prediction.mask); }
  detections.push_back(std::move(detection));
 }
 nlohmann::json payload = {
  {"dataset_index", record.dataset_index},
  {"image_id", record.image_id},
  {"detections", std::move(detections)},
 };
 if (!record.source_name.empty()) { payload["source_name"] = record.source_name; }
 return payload;
}
[[nodiscard]] runtime::RuntimeElementType runtime_type(const at::ScalarType type) {
 if (type == at::kFloat) { return runtime::RuntimeElementType::Float32; }
 if (type == at::kHalf) { return runtime::RuntimeElementType::Float16; }
 throw std::invalid_argument("RF-DETR input must be float16 or float32");
}
[[nodiscard]] runtime::RuntimeTensorBuffer input_buffer(const torch::Tensor& input) {
 runtime::RuntimeShape shape{.rank = static_cast<std::uint8_t>(input.dim())};
 if (input.dim() > static_cast<std::int64_t>(runtime::kMaximumRuntimeRank)) { throw std::invalid_argument("RF-DETR input rank exceeds runtime bound"); }
 for (std::int64_t index = 0; index < input.dim(); ++index) { shape.extents[static_cast<std::size_t>(index)] = input.size(index); }
 return {
  .device_data = input.data_ptr(),
  .capacity_bytes = static_cast<std::size_t>(input.numel() * input.element_size()),
  .shape = shape,
  .element_type = runtime_type(input.scalar_type()),
 };
}
struct ResolvedPredictionDemand final {
 bool pixels_requested = false;
 bool pixels_admitted = false;
 bool encoded_masks = false;
 bool preview_masks = false;
};
struct AnnotationBatch final {
 torch::Tensor boxes;
 torch::Tensor labels;
 torch::Tensor scores;
 torch::Tensor masks;
 torch::Tensor keypoints, keypoint_counts;
 torch::Tensor compact_boxes, compact_labels, compact_scores, compact_keypoints, compact_keypoint_counts;
 std::vector<runtime::AnalysisAnnotationStorage> storage;
 std::vector<PostprocessedSelection> selections;
 std::vector<RfdetrOutputSelection> runtime_selections;
 bool want_masks = false;
 bool encoded_masks = false;
 bool preview_masks = false;
 std::vector<ResolvedPredictionDemand> demand;
 bool raw_preview = false;
 std::string preview_failure;
};
class PredictionBackend final {
public:
 PredictionBackend(const PredictRequest& options, ResolvedInferenceArtifact artifact, const runtime::BorrowedCommandStream command_stream,
  std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner> retirement, mmltk::frameworks::gpu::PinnedHostBuffer::Operations operations)
     : retirement_(std::move(retirement)),
       operations_(operations),
       artifact_(std::move(artifact)),
       maximum_detections_(options.max_dets_per_image),
       device_(options.device_id),
       command_stream_(command_stream),
       compilation_mode_(options.compilation_mode),
       requested_batch_(options.batch_size) {}
 void Initialize(const PredictRequest& options, std::stop_token stop) {
  if (maximum_detections_ != 0) validate_prediction_candidates(maximum_detections_);
  switch (artifact_.kind) {
   case InferenceArtifactKind::Weights: {
    auto resolved = resolve_model_state(artifact_.path, options.preset_name, options.resolution, options.class_layout_path, artifact_.admission, stop);
    artifact_.admission = resolved.model_state.class_artifact;
    artifacts_ = std::move(resolved.artifacts);
    if (maximum_detections_ == 0) maximum_detections_ = artifacts_.config.num_select;
    static_cast<void>(
     PredictionCapacity::Resolve(maximum_detections_, 1U, artifacts_.config.num_queries, artifacts_.config.num_classes, artifacts_.config.resolution, artifacts_.config.resolution, false));
    native_ = std::make_unique<NativeRfDetrModel>(artifacts_.config, artifacts_.class_layout);
    PreparePostprocess();
    auto& technical_model = (*native_);
    technical_model.commit_normalized_state(technical_model.stage_normalized_state(resolved.model_state.entries(), detail::NormalizedModelStateAdmission::RequiredCore));
    technical_model.to(torch::Device(torch::kCUDA, static_cast<c10::DeviceIndex>(device_)));
    technical_model.eval();
    technical_model.freeze_inference_weights();
    technical_model.optimize_for_inference(mmltk::common::math::checked_cast<int>(options.batch_size, "native inference batch exceeds supported compilation range"), false, options.compilation_mode);
    native_input_type_ = resolve_cuda_precision(options.precision, device_);
    switch (options.precision) {
     case ComputePrecision::Float32: native_precision_ = torch_cuda::TorchCudaPrecision::Float32; break;
     case ComputePrecision::Float16: native_precision_ = torch_cuda::TorchCudaPrecision::Float16; break;
     case ComputePrecision::BFloat16: native_precision_ = torch_cuda::TorchCudaPrecision::BFloat16; break;
    }
    native_autocast_enabled_ = native_input_type_ != at::kFloat;
    resolution_ = static_cast<std::uint32_t>(artifacts_.config.resolution);
    return;
   }
   case InferenceArtifactKind::Onnx:
   case InferenceArtifactKind::TensorRt: break;
   default: throw std::invalid_argument("invalid RF-DETR inference artifact kind");
  }
  artifacts_ = describe_inference_artifact(options, artifact_, options.resolution);
  if (maximum_detections_ == 0) maximum_detections_ = artifacts_.config.num_select;
  runtime_ = make_rfdetr_runtime_backend({
   .artifacts = options,
   .backend = artifact_.backend_name,
   .device = options.device_id,
   .command_stream = command_stream_,
   .static_resolution = options.resolution > 0 ? static_cast<std::uint32_t>(options.resolution) : 0U,
   .maximum_detections = maximum_detections_,
   .save_compiled_model_path = {},
   .allow_fp16 = options.precision == ComputePrecision::Float16,
   .admission = artifact_.admission,
   .stop = stop,
   .retirement = retirement_,
   .registered_host_operations = operations_,
  });
  artifact_.admission = runtime_->class_artifact();
  resolution_ = runtime_->static_resolution();
  artifacts_.config.resolution = static_cast<int>(resolution_);
  artifacts_.class_layout = runtime_->class_layout()->record();
  artifacts_.artifact_sha256 = runtime_->artifact_sha256();
  const auto& shape = runtime_->logits_shape();
  static_cast<void>(PredictionCapacity::Resolve(maximum_detections_, 1U, shape.extents[1], shape.extents[2], resolution_, resolution_, false));
  artifacts_.config.task = runtime_->output_contract().task;
  artifacts_.config.keypoints_per_class = runtime_->output_contract().keypoints_per_class;
  artifacts_.config.num_queries = static_cast<int>(shape.extents[1]);
  artifacts_.config.num_classes = static_cast<int>(shape.extents[2]);
  artifacts_.source_num_queries = artifacts_.config.num_queries;
 }
 PredictionBackend(const PredictionBackend& source, runtime::BorrowedCommandStream stream, std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner> retirement)
     : retirement_(std::move(retirement)),
       operations_(source.operations_),
       artifact_(source.artifact_),
       artifacts_(source.artifacts_),
       maximum_detections_(source.maximum_detections_),
       resolution_(source.resolution_),
       device_(source.device_),
       command_stream_(stream),
       native_input_type_(source.native_input_type_),
       native_precision_(source.native_precision_),
       native_autocast_enabled_(source.native_autocast_enabled_),
       compilation_mode_(source.compilation_mode_),
       requested_batch_(source.requested_batch_) {}
 void Clone(const PredictionBackend& source) {
  if (source.native_) {
   native_ = source.native_->make_inference_clone(static_cast<std::int32_t>(requested_batch_), compilation_mode_);
   PreparePostprocess();
  } else
   runtime_ = source.runtime_->MakeLane(command_stream_, retirement_);
 }
 void PreparePostprocess() {
  postprocess_ = std::make_unique<PostprocessLane>(native_->class_layout());
  postprocess_->Prepare(torch::Device(torch::kCUDA, static_cast<c10::DeviceIndex>(device_)));
 }
 ~PredictionBackend() { static_cast<void>(Close()); }
 [[nodiscard]] std::size_t batch_size() const {
  if (runtime_ && runtime_->model_info().input.shape.extents[0] > 0) return static_cast<std::size_t>(runtime_->model_info().input.shape.extents[0]);
  return requested_batch_;
 }
 void Settle() {
  if (pending_) {
   runtime_->ReleaseAfterCompletion(std::move(*pending_));
   pending_.reset();
  }
 }
 [[nodiscard]] const std::shared_ptr<const ClassArtifactAdmission>& class_artifact() const noexcept { return artifact_.admission; }
 [[nodiscard]] const std::string& name() const noexcept { return artifact_.backend_name; }
 [[nodiscard]] std::uint32_t resolution() const noexcept { return resolution_; }
 [[nodiscard]] at::ScalarType input_type() const noexcept {
  if (runtime_ && runtime_->model_info().input.element_type == runtime::RuntimeElementType::Float16) { return at::kHalf; }
  return native_ ? native_input_type_ : at::kFloat;
 }
 [[nodiscard]] bool has_masks() const noexcept { return native_ ? artifacts_.config.has_masks() : runtime_->has_masks(); }
 [[nodiscard]] std::size_t capacity(std::size_t batch, std::uint32_t width, std::uint32_t height, bool masks) const {
  return PredictionCapacity::Resolve(maximum_detections_, batch, artifacts_.config.num_queries, artifacts_.config.num_classes, width, height, masks, class_layout()->eligible_count()).candidates;
 }
 [[nodiscard]] std::uint32_t keypoint_capacity() const noexcept {
  const auto& counts = artifacts_.config.keypoints_per_class;
  return counts.empty() ? 0U : *std::max_element(counts.begin(), counts.end());
 }
 [[nodiscard]] std::size_t candidate_count() const noexcept { return maximum_detections_; }
 [[nodiscard]] const ResolvedModelArtifacts& artifacts() const noexcept { return artifacts_; }
 [[nodiscard]] const std::shared_ptr<const ResolvedClassLayout>& class_layout() const noexcept { return native_ ? native_->class_layout() : runtime_->class_layout(); }
 void Execute(const torch::Tensor& input, AnnotationBatch& annotations) {
  if (runtime_) {
   pending_.emplace(runtime_->Run(input_buffer(input), annotations.storage, annotations.runtime_selections, annotations.want_masks));
   for (std::size_t index = 0; index < annotations.runtime_selections.size(); ++index) {
    const auto& selected = annotations.runtime_selections[index];
    if (selected.query_indices.device_data == nullptr) {
     annotations.selections[index] = {};
     continue;
    }
    const auto view = [&](const runtime::RuntimeTensorBuffer& buffer, at::ScalarType type) {
     return torch::from_blob(buffer.device_data, at::IntArrayRef(buffer.shape.extents.data(), buffer.shape.rank), input.options().dtype(type));
    };
    auto& destination = annotations.selections[index];
    destination = {.query_indices = view(selected.query_indices, at::kLong)};
    if (selected.keypoints) {
     destination.keypoints = view(*selected.keypoints, at::kFloat);
     destination.keypoint_counts = view(*selected.keypoint_counts, at::kInt);
    }
    if (annotations.want_masks && selected.mask_logits)
     destination.mask_logits = view(*selected.mask_logits, selected.mask_logits->element_type == runtime::RuntimeElementType::Float16 ? at::kHalf : at::kFloat);
   }
   return;
  }
  ExecuteNative(input, annotations.storage, annotations.selections, annotations.want_masks, 0.0F);
 }
 void ExecuteNative(const torch::Tensor& input, std::span<runtime::AnalysisAnnotationStorage> storage, std::span<PostprocessedSelection> selections, bool masks, float threshold) {
  struct NativeCall {
   PredictionBackend& owner;
   const torch::Tensor& input;
   std::span<runtime::AnalysisAnnotationStorage> storage;
   std::span<PostprocessedSelection> selections;
   bool masks;
   float threshold;
  } call{*this, input, storage, selections, masks, threshold};
  torch_cuda::run_with_torch_cuda_scope(
   {.device = device_, .stream = command_stream_.native_handle, .inference_mode = true, .autocast = native_autocast_enabled_, .precision = native_precision_}, &call, [](void* opaque) {
   auto& c = *static_cast<NativeCall*>(opaque);
   c.owner.WriteNative(c.input, c.storage, c.selections, c.masks, c.threshold);
  });
 }
 [[nodiscard]] runtime::RuntimeStatus Close() noexcept {
  if (runtime_) {
   const auto status = runtime_->Close();
   if (status != runtime::kRuntimeSuccess) return status;
   pending_.reset();
   runtime_.reset();
  }
  if (native_) {
   const auto selected = cudaSetDevice(device_);
   if (selected != cudaSuccess) return static_cast<runtime::RuntimeStatus>(selected);
   const auto settled = cudaStreamSynchronize(reinterpret_cast<cudaStream_t>(command_stream_.native_handle));
   if (settled != cudaSuccess) return static_cast<runtime::RuntimeStatus>(settled);
   if (count_storage_) {
    const auto status = count_storage_->ReleaseSettled();
    if (status != CUDA_SUCCESS && status != CUDA_ERROR_NOT_READY) return static_cast<runtime::RuntimeStatus>(status);
    count_storage_.reset();
   }
   postprocess_.reset();
   native_.reset();
  }
  return runtime::kRuntimeSuccess;
 }

private:
 void WriteNative(const torch::Tensor& input, std::span<runtime::AnalysisAnnotationStorage> planes, std::span<PostprocessedSelection> selections, bool masks, float threshold) {
  if (!nested_mask_.defined() || nested_mask_.size(0) != input.size(0)) nested_mask_ = torch::zeros({input.size(0), input.size(2), input.size(3)}, input.options().dtype(torch::kBool));
  const ModelOutputs outputs = (*native_).forward(NestedTensor{input, nested_mask_}, masks);
  assert_inference_output_dtype(outputs.main, native_input_type_, "native RF-DETR inference");
  PredictionCountStorage::Prepare(count_storage_, planes.size(), device_, retirement_, operations_);
  for (std::size_t index = 0U; index < planes.size(); ++index) {
   auto& storage = planes[index];
   const auto count = std::min({maximum_detections_, storage.value_capacity, static_cast<std::size_t>(outputs.main.pred_logits.size(1) * outputs.main.pred_logits.size(2))});
   storage.class_catalog = native_->class_layout()->catalog();
   storage.class_domain = native_->class_layout()->domain();
   storage.masks_available = false;
   if (count == 0) {
    storage.count.Reset();
    if (!selections.empty()) selections[index] = {};
    continue;
   }
   auto processed = select_output_batch_fixed_size(
    OutputTensors{
     .pred_logits = outputs.main.pred_logits.narrow(0, static_cast<std::int64_t>(index), 1),
     .pred_boxes = outputs.main.pred_boxes.narrow(0, static_cast<std::int64_t>(index), 1),
     .pred_masks = masks && outputs.main.pred_masks ? std::optional{outputs.main.pred_masks->narrow(0, static_cast<std::int64_t>(index), 1)} : std::nullopt,
     .pred_keypoints = outputs.main.pred_keypoints ? std::optional{outputs.main.pred_keypoints->narrow(0, index, 1)} : std::nullopt,
     .keypoints_per_class = native_->config().keypoints_per_class,
    },
    storage.source_region.height, storage.source_region.width, static_cast<std::int64_t>(count), masks, postprocess_.get());
   const auto count_selected = processed.scores.size(1);
   const auto write = [&]<std::meta::info Member>(const torch::Tensor& values) {
    const auto& destination = storage.[:Member:];
    constexpr auto rule = runtime::analysis_plane_rule<Member>;
    const auto needed = rule.describe({static_cast<std::uint32_t>(count_selected)});
    if (!destination.covers(needed, runtime::AnalysisExtent::Prefix)) throw std::invalid_argument("Native RF-DETR output exceeds caller storage");
    auto options = input.options().dtype(rule.scalar == runtime::AnalysisElementType::Int32 ? at::kInt : at::kFloat);
    torch::from_blob(reinterpret_cast<void*>(destination.address), values.sizes(), options).copy_(values);
   };
   using Storage = runtime::AnalysisAnnotationStorage;
   write.template operator()<^^Storage::boxes_xyxy>(processed.boxes[0]);
   write.template operator()<^^Storage::class_references>(processed.labels[0]);
   write.template operator()<^^Storage::confidences>(processed.scores[0]);
   write_analysis_keypoints(processed, storage);
   if (storage.colors_rgb.address) build_instance_colors_async(reinterpret_cast<const std::int32_t*>(storage.class_references.address), count_selected,
     static_cast<int>(class_layout()->semantic() ? class_layout()->catalog()->size() : class_layout()->output_width()), reinterpret_cast<std::uint8_t*>(storage.colors_rgb.address),
     reinterpret_cast<cudaStream_t>(command_stream_.native_handle));
   if (!selections.empty()) selections[index] = processed;
   else if (processed.mask_logits && storage.masks.address) {
    const auto& logits = *processed.mask_logits;
    const auto h = logits.size(2), w = logits.size(3);
    auto type = storage.masks.element_type;
    const runtime::AnalysisOutputCapacity needed{static_cast<std::uint32_t>(count_selected), 0, static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(h), type};
    if ((type != runtime::AnalysisElementType::Float32 && type != runtime::AnalysisElementType::Float16) ||
        !storage.masks.covers(runtime::analysis_plane_rule<^^Storage::masks>.describe(needed), runtime::AnalysisExtent::Prefix))
     throw std::invalid_argument("Native RF-DETR masks exceed caller storage");
    const auto scalar = type == runtime::AnalysisElementType::Float32 ? at::kFloat : at::kHalf;
    auto target = torch::from_blob(reinterpret_cast<void*>(storage.masks.address), {count_selected, h, w}, input.options().dtype(scalar));
    auto indices = processed.query_indices.flatten();
    if (logits.scalar_type() == scalar) at::index_select_out(target, logits.squeeze(0), 0, indices);
    else target.copy_(logits.squeeze(0).index_select(0, indices));
    storage.masks_available = true;
   }
   if (threshold > 0.0F) processed.counts = torch::minimum(processed.counts, (processed.scores >= threshold).sum(1).to(processed.counts.options()));
   count_storage_->Publish(index, processed.counts, storage);
   storage.class_catalog = native_->class_layout()->catalog();
   storage.class_domain = native_->class_layout()->domain();
  }
 }
 std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner> retirement_;
 mmltk::frameworks::gpu::PinnedHostBuffer::Operations operations_;
 ResolvedInferenceArtifact artifact_;
 ResolvedModelArtifacts artifacts_;
 std::shared_ptr<RfdetrRuntimeBackend> runtime_;
 std::shared_ptr<NativeRfDetrModel> native_;
 std::unique_ptr<PostprocessLane> postprocess_;
 std::shared_ptr<PredictionCountStorage> count_storage_;
 std::size_t maximum_detections_ = 0U;
 std::uint32_t resolution_ = 0U;
 int device_ = 0;
 runtime::BorrowedCommandStream command_stream_{};
 at::ScalarType native_input_type_ = at::kFloat;
 torch_cuda::TorchCudaPrecision native_precision_ = torch_cuda::TorchCudaPrecision::Float32;
 bool native_autocast_enabled_ = false;
 CompilationMode compilation_mode_ = CompilationMode::kNone;
 std::size_t requested_batch_ = 1;
 std::optional<runtime::RuntimeSubmission> pending_;
 torch::Tensor nested_mask_;
};
void prepare_annotations(AnnotationBatch& result, std::size_t batch, std::size_t capacity, std::uint32_t width, std::uint32_t height, int device, bool masks, bool raw_preview, std::uint32_t joints) {
 const auto cuda = torch::TensorOptions().device(torch::kCUDA, static_cast<c10::DeviceIndex>(device));
 using Storage = runtime::AnalysisAnnotationStorage;
 const runtime::AnalysisOutputCapacity limits{mmltk::common::math::checked_cast<std::uint32_t>(capacity, "prediction annotation capacity"), raw_preview ? joints : 0};
 result.want_masks = masks;
 result.raw_preview = raw_preview;
 result.preview_failure.clear();
 result.selections.resize(batch);
 result.runtime_selections.assign(batch, {});
 result.storage.assign(batch, Storage{.source_region = {.width = width, .height = height}, .value_capacity = capacity, .keypoint_capacity = limits.joints});
 const auto prepare = [&]<std::meta::info Member>(torch::Tensor& tensor) {
  constexpr auto rule = runtime::analysis_plane_rule<Member>;
  const auto plane = rule.describe(limits);
  if constexpr (rule.head == runtime::AnalysisPlaneHead::Keypoints)
   static_cast<void>(checked_prediction_extent(batch, plane.capacity_bytes, kMaximumPredictionTensorBytes));
  std::array<std::int64_t, runtime::kMaximumAnalysisRank + 1> shape{static_cast<std::int64_t>(batch)};
  std::copy_n(plane.shape.extents, plane.shape.rank, shape.begin() + 1);
  const at::IntArrayRef dimensions{shape.data(), std::size_t{1} + plane.shape.rank};
  static_assert(rule.scalar == runtime::AnalysisElementType::Float32 || rule.scalar == runtime::AnalysisElementType::Int32);
  if (!tensor.defined() || tensor.get_device() != device)
   tensor = torch::empty(dimensions, cuda.dtype(rule.scalar == runtime::AnalysisElementType::Float32 ? at::kFloat : at::kInt));
  else
   tensor.resize_(dimensions);
  for (std::size_t index = 0; index < batch; ++index) {
   auto& buffer = result.storage[index].[:Member:];
   buffer = plane;
   buffer.address = reinterpret_cast<std::uintptr_t>(tensor[index].data_ptr());
  }
 };
 prepare.template operator()<^^Storage::boxes_xyxy>(result.boxes);
 prepare.template operator()<^^Storage::class_references>(result.labels);
 prepare.template operator()<^^Storage::confidences>(result.scores);
 if (limits.joints) {
  prepare.template operator()<^^Storage::keypoints>(result.keypoints);
  prepare.template operator()<^^Storage::keypoint_counts>(result.keypoint_counts);
 }
}
struct PredictionReadback final {
 explicit PredictionReadback(int device, const std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner>& retirement, mmltk::frameworks::gpu::PinnedHostBuffer::Operations operations,
  mmltk::backend::ml::cuda::NumaHostTensor& delivery_indices)
     : boxes(device, {}, retirement, operations),
       labels(device, {}, retirement, operations),
       scores(device, {}, retirement, operations),
       masks(device, {}, retirement, operations),
       keypoints(device, {}, retirement, operations),
       indices(delivery_indices) {}
 [[nodiscard]] CUresult Close() {
  box_values = label_values = score_values = mask_values = index_values = keypoint_values = torch::Tensor{};
  for (auto* host : {&boxes, &labels, &scores, &masks, &keypoints}) {
   const auto status = host->ReleaseSettled();
   if (status != CUDA_SUCCESS && status != CUDA_ERROR_NOT_READY) return status;
  }
  device_indices = selected_queries = packed_masks = torch::Tensor{};
  mask_workspace.ResetSettled();
  return CUDA_SUCCESS;
 }
 void Enqueue(AnnotationBatch& batch) {
  box_values = boxes.view(batch.boxes.sizes(), at::kFloat);
  label_values = labels.view(batch.labels.sizes(), at::kInt);
  score_values = scores.view(batch.scores.sizes(), at::kFloat);
  box_values.copy_(batch.boxes, true);
  label_values.copy_(batch.labels, true);
  score_values.copy_(batch.scores, true);
  if (!batch.selections.empty() && batch.selections.front().keypoints) {
   const auto& first = *batch.selections.front().keypoints;
   const std::vector<int64_t> shape{static_cast<int64_t>(batch.selections.size()), first.size(1), first.size(2), first.size(3)};
   static_cast<void>(checked_prediction_extent(batch.selections.size() * first.size(1), first.size(2) * sizeof(KeypointPrediction), kMaximumPredictionTensorBytes));
   keypoint_values = keypoints.view(shape, at::kFloat);
   for (std::size_t index = 0; index < batch.selections.size(); ++index) {
    if (!batch.selections[index].keypoints) throw std::invalid_argument("prediction batch omitted keypoints");
    keypoint_values[index].copy_((*batch.selections[index].keypoints)[0], true);
   }
  } else
   keypoint_values = torch::Tensor{};
 }
 void Read(AnnotationBatch& batch) {
  const auto stream = c10::cuda::getCurrentCUDAStream(batch.boxes.get_device());
  const auto status = cudaStreamSynchronize(stream.stream());
  if (status != cudaSuccess) throw runtime::CudaOperationError{status, "prediction readback completion"};
  for (auto& annotation : batch.storage) annotation.count.SettleAfterCompletion(annotation.value_capacity);
  index_values = indices.view(batch.labels.sizes(), at::kLong);
 }
 mmltk::backend::ml::cuda::NumaHostTensor boxes, labels, scores, masks, keypoints;
 mmltk::backend::ml::cuda::NumaHostTensor& indices;
 torch::Tensor device_indices, selected_queries, packed_masks;
 SelectedMaskWorkspace mask_workspace;
 torch::Tensor box_values, label_values, score_values, mask_values, index_values, keypoint_values;
};
ResolvedPredictionDemand prediction_demand(
 const PredictRequest& options, const PredictionBackend& backend, const PredictionDelivery& delivery, const PredictionRecord& record, std::uint32_t width, std::uint32_t height) {
 const auto requested = delivery.demand ? delivery.demand(record.dataset_index) : PredictionDemand{};
 const bool bounded = width <= delivery.maximum_pixel_width && height <= delivery.maximum_pixel_height;
 const bool pixels = (delivery.source_pixels || requested.source_pixels || requested.native_pixels) && static_cast<bool>(delivery.completed);
 const bool admitted = pixels && (requested.native_pixels || bounded);
 return {
  .pixels_requested = pixels,
  .pixels_admitted = admitted,
  .encoded_masks = ((delivery.encoded_masks && options.include_masks) || requested.encoded_masks) && backend.has_masks(),
  .preview_masks = admitted && ((bounded && (delivery.source_pixels || requested.source_pixels) && options.include_masks) || requested.preview_masks) && backend.has_masks()
 };
}
struct PredictionSourceStorage final {
 std::array<torch::Tensor, 15U> products;
 std::shared_ptr<void> backend_masks;
 std::shared_ptr<void> source;
};
void deliver_prediction(const PredictionDelivery& delivery, const PredictionRecord& record, PredictionPixels pixels, const AnnotationBatch& annotations, std::size_t index,
 const PredictionReadback& readback, std::shared_ptr<void> source) {
 if (!delivery.completed) return;
 if (!annotations.demand[index].pixels_requested)
  pixels = {};
 else if (!annotations.preview_failure.empty())
  pixels = {.preview_failure = annotations.preview_failure};
 else if (!annotations.demand[index].pixels_admitted)
  pixels = {.preview_failure = "Prediction preview exceeds the visual dimensions"};
 else if (pixels.chw || pixels.rgb8) {
  try {
   pixels.custody = std::make_shared<PredictionSourceStorage>(PredictionSourceStorage{
    {annotations.boxes, annotations.labels, annotations.scores, annotations.masks, annotations.compact_boxes, annotations.compact_labels, annotations.compact_scores, readback.device_indices,
     readback.index_values, annotations.selections[index].query_indices, annotations.selections[index].mask_logits.value_or(torch::Tensor{}), annotations.keypoints, annotations.keypoint_counts,
     annotations.compact_keypoints, annotations.compact_keypoint_counts},
    annotations.runtime_selections[index].custody, std::move(source)
   });
  } catch (...) { pixels = {.preview_failure = "Prediction source custody allocation failed"}; }
 }
 const runtime::AnalysisAnnotationStorage unavailable{.source_region = annotations.storage[index].source_region};
 const auto& current = pixels.chw || pixels.rgb8 ? annotations.storage[index] : unavailable;
 delivery.completed(record, std::move(pixels), current);
}
[[nodiscard]] std::vector<Prediction> copy_predictions(AnnotationBatch& batch, std::size_t index, float threshold, PredictionReadback& storage, int class_count) {
 const auto count = batch.storage[index].count.value();
 if (count == 0) return {};
 const auto boxes = storage.box_values[index];
 const auto labels = storage.label_values[index];
 const auto scores = storage.score_values[index];
 auto selected_indices = storage.index_values[index].narrow(0, 0, static_cast<std::int64_t>(count));
 auto* retained = selected_indices.data_ptr<std::int64_t>();
 std::vector<Prediction> result;
 const auto* box_values = boxes.data_ptr<float>();
 const auto* label_values = labels.data_ptr<std::int32_t>();
 const auto* score_values = scores.data_ptr<float>();
 std::size_t survivors = 0U;
 for (std::size_t detection = 0U; detection < count; ++detection) {
  if (label_values[detection] < 0 || label_values[detection] >= class_count) throw std::runtime_error("RF-DETR prediction class index is out of range");
  if (score_values[detection] < threshold) { continue; }
  retained[survivors++] = static_cast<std::int64_t>(detection);
 }
 result.reserve(survivors);
 for (std::size_t survivor = 0; survivor < survivors; ++survivor) {
  const auto detection = static_cast<std::size_t>(retained[survivor]);
  result.push_back({
   .class_reference = label_values[detection],
   .score = score_values[detection],
   .bbox_xyxy =
    {
     box_values[detection * 4U],
     box_values[detection * 4U + 1U],
     box_values[detection * 4U + 2U],
     box_values[detection * 4U + 3U],
    },
   .mask = {},
   .has_mask = false,
  });
 }
 if (storage.keypoint_values.defined()) {
  const auto& catalog = batch.storage[index].class_catalog;
  if (!catalog) throw std::invalid_argument("keypoint predictions require a semantic catalog");
  for (std::size_t survivor = 0; survivor < survivors; ++survivor) {
   auto& prediction = result[survivor];
   const auto joints = catalog->keypoints(prediction.class_reference).names.size();
   if (joints > static_cast<std::size_t>(storage.keypoint_values.size(2))) throw std::invalid_argument("prediction keypoint extent differs from schema");
   const auto* source = storage.keypoint_values.data_ptr<float>() + index * storage.keypoint_values.stride(0) + retained[survivor] * storage.keypoint_values.stride(1);
   prediction.keypoints.reserve(joints);
   for (std::size_t joint = 0; joint < joints; ++joint) {
    const auto point = KeypointPredictionPacket::load(source + joint * KeypointPredictionPacket::size);
    prediction.keypoints.push_back(decode_prediction_keypoint(point));
   }
  }
 }
 auto& annotation = batch.storage[index];
 using Storage = runtime::AnalysisAnnotationStorage;
 const auto source_region = annotation.source_region;
 const runtime::AnalysisOutputCapacity compact_limits{static_cast<std::uint32_t>(result.size()), annotation.keypoint_capacity, source_region.width, source_region.height};
 const auto scalar_layout = annotation;
 annotation = {};
 annotation.source_region = source_region;
 annotation.class_domain = scalar_layout.class_domain;
 annotation.class_catalog = scalar_layout.class_catalog;
 batch.preview_failure.clear();
 if (result.empty() || (!batch.raw_preview && !batch.want_masks)) return result;
 const auto active = static_cast<std::int64_t>(result.size());
 selected_indices = selected_indices.narrow(0, 0, active);
 const auto& selection = batch.selections[index];
 const auto cuda = selection.query_indices.options();
 const auto stream = c10::cuda::getCurrentCUDAStream(batch.boxes.get_device()).stream();
 PredictionRawPreparation preview(batch.raw_preview, annotation, batch.preview_failure, stream);
 const auto upload_survivors = [&] {
  if (!storage.device_indices.defined())
   storage.device_indices = torch::empty({active}, cuda);
  else
   storage.device_indices.resize_({active});
  storage.device_indices.copy_(selected_indices, true);
 };
 // Mask query selection is semantic work. BBox-only survivor upload belongs
 // entirely to optional preview preparation.
 if (batch.encoded_masks) upload_survivors();
 preview.Execute([&] {
  if (!batch.encoded_masks) upload_survivors();
  annotation = scalar_layout;
  annotation.masks = {};
  annotation.count.SetKnown(result.size(), annotation.value_capacity);
  // Reused compact buffers pair the callback metadata with precisely these survivors.
  const auto compact = [&]<std::meta::info Member>(torch::Tensor& destination, const torch::Tensor& candidates) {
   if (!destination.defined()) destination = torch::empty({0}, candidates.options());
   auto shape = candidates.sizes().vec();
   shape[0] = active;
   destination.resize_(shape);
   at::index_select_out(destination, candidates, 0, storage.device_indices);
   annotation.[:Member:] = runtime::analysis_plane_rule<Member>.describe(compact_limits, reinterpret_cast<std::uintptr_t>(destination.data_ptr()));
  };
  compact.template operator()<^^Storage::boxes_xyxy>(batch.compact_boxes, batch.boxes[index]);
  compact.template operator()<^^Storage::class_references>(batch.compact_labels, batch.labels[index]);
  compact.template operator()<^^Storage::confidences>(batch.compact_scores, batch.scores[index]);
  if (scalar_layout.keypoints_available) {
   compact.template operator()<^^Storage::keypoints>(batch.compact_keypoints, batch.keypoints[index]);
   compact.template operator()<^^Storage::keypoint_counts>(batch.compact_keypoint_counts, batch.keypoint_counts[index]);
  }
  annotation.value_capacity = result.size();
 });
 if (!batch.encoded_masks && (!batch.preview_masks || !preview.available())) return result;
 const auto materialize_masks = [&] {
  const auto raw_mask_work = [&](auto&& work) {
   if (batch.encoded_masks)
    preview.Execute(std::forward<decltype(work)>(work));
   else
    std::forward<decltype(work)>(work)();
  };
  if (!selection.mask_logits) throw std::runtime_error("RF-DETR requested mask output is absent");
  if (!storage.selected_queries.defined()) storage.selected_queries = torch::empty({0}, cuda);
  storage.selected_queries.resize_({1, active});
  at::index_select_out(storage.selected_queries, selection.query_indices, 1, storage.device_indices);
  const auto width = source_region.width;
  const auto height = source_region.height;
  const auto pixels = checked_prediction_extent(width, height, kMaximumEncodedMaskPixels);
  const auto plan = PredictionMaskChunk::Resolve(result.size(), selection.mask_logits->size(2), selection.mask_logits->size(3), height, width, selection.mask_logits->element_size());
  const auto per_chunk = plan.count;
  const auto retained_capacity = storage.mask_workspace.RetainedCapacity(storage.masks.capacity_bytes());
  const auto packed_capacity = storage.packed_masks.defined() ? storage.packed_masks.storage().nbytes() : 0U;
  auto readback = PredictionMaskReadback::Resolve(plan, pixels, batch.encoded_masks, retained_capacity, packed_capacity);
  if (!readback.FitsRetained(retained_capacity, packed_capacity, plan.retained_limit)) {
   // Host access has settled at the previous encoded chunk. Preview work and
   // scratch destruction stay ordered on the inference stream. Clear every
   // host alias before releasing the registered pages.
   storage.mask_values = torch::Tensor{};
   const auto released = storage.masks.ReleaseSettled();
   if (released != CUDA_SUCCESS) throw std::runtime_error("prediction mask scratch is still borrowed");
   storage.packed_masks = torch::Tensor{};
   storage.mask_workspace.ResetSettled();
   readback = PredictionMaskReadback::Resolve(plan, pixels, batch.encoded_masks, {}, 0U);
  }
  if (batch.preview_masks)
   raw_mask_work([&] {
    static_cast<void>(checked_prediction_extent(result.size(), pixels, kMaximumPredictionTensorBytes));
    if (!batch.masks.defined())
     batch.masks = torch::empty({active, height, width}, batch.boxes.options().dtype(torch::kUInt8));
    else
     batch.masks.resize_({active, height, width});
   });
  std::size_t remaining_runs = kMaximumPredictionMaskRuns;
  for (std::size_t start = 0; start < result.size(); start += per_chunk) {
   const auto chunk_size = std::min(per_chunk, result.size() - start);
   const auto chunk = static_cast<std::int64_t>(chunk_size);
   const auto masks = storage.mask_workspace.Materialize(*selection.mask_logits, storage.selected_queries.narrow(1, static_cast<std::int64_t>(start), chunk), height, width)[0];
   if (batch.preview_masks) raw_mask_work([&] { batch.masks.narrow(0, static_cast<std::int64_t>(start), chunk).copy_(masks); });
   if (!batch.encoded_masks) continue;
   storage.mask_values = torch::Tensor{};
   if (readback.packed) {
    if (!storage.packed_masks.defined()) storage.packed_masks = torch::empty({0}, masks.options().dtype(torch::kUInt8));
    storage.packed_masks.resize_({1, chunk, static_cast<std::int64_t>(readback.bytes_per_mask)});
    pack_bool_masks_cuda_into(masks.unsqueeze(0), storage.packed_masks);
    storage.mask_values = storage.masks.view(storage.packed_masks.sizes(), torch::kUInt8);
    storage.mask_values.copy_(storage.packed_masks, true);
   } else {
    storage.mask_values = storage.masks.view(masks.sizes(), torch::kBool);
    storage.mask_values.copy_(masks, true);
   }
   const auto status = cudaStreamSynchronize(c10::cuda::getCurrentCUDAStream(batch.boxes.get_device()).stream());
   if (status != cudaSuccess) throw runtime::CudaOperationError{status, "prediction mask chunk completion"};
   for (std::size_t offset = 0; offset < chunk_size; ++offset) {
    auto& prediction = result[start + offset];
    if (readback.packed) {
     encode_mask_from_packed_data_into(storage.mask_values.data_ptr<std::uint8_t>() + offset * readback.bytes_per_mask, height, width, prediction.mask, remaining_runs);
    } else {
     const auto* values = storage.mask_values.data_ptr<bool>();
     encode_mask_values_into(height, width, prediction.mask, [values, offset, pixels](std::uint32_t pixel) { return values[offset * pixels + pixel]; }, remaining_runs);
    }
    remaining_runs -= prediction.mask.runs.size();
    prediction.has_mask = true;
   }
  }
  annotation.masks_available = batch.preview_masks && preview.available();
  if (annotation.masks_available)
   annotation.masks = runtime::analysis_plane_rule<^^Storage::masks>.describe(compact_limits, reinterpret_cast<std::uintptr_t>(batch.masks.data_ptr()));
 };
 if (batch.encoded_masks)
  materialize_masks();
 else
  preview.Execute(materialize_masks);
 return result;
}
using DecodedPredictionImage = std::unique_ptr<stbi_uc, decltype(&stbi_image_free)>;
void complete_prediction_record(PredictionRecord& record, std::size_t index, const PredictRequest& options, const PredictionBackend& backend, AnnotationBatch& annotations,
 PredictionReadback& readback, const PredictionDelivery& delivery, PredictionRunResult& result, std::size_t total, PredictionPixels pixels, std::shared_ptr<void> source = {},
 DecodedPredictionImage* decoded_source = nullptr) {
 annotations.encoded_masks = annotations.demand[index].encoded_masks;
 annotations.preview_masks = annotations.demand[index].preview_masks;
 annotations.want_masks = annotations.encoded_masks || annotations.preview_masks;
 annotations.raw_preview = annotations.demand[index].pixels_admitted;
 record.detections = copy_predictions(
  annotations, index, options.threshold, readback, static_cast<int>(backend.class_layout()->semantic() ? backend.class_layout()->catalog()->size() : backend.class_layout()->output_width()));
 for (auto& detection : record.detections) {
  detection.image_id = static_cast<int>(record.image_id);
  detection.class_domain = backend.class_layout()->domain();
 }
 if (delivery.completed) {
  // Decoded images keep unique ownership until semantics are complete and
  // pixels are requested. The shared control block is optional preview work.
  if (decoded_source && annotations.demand[index].pixels_admitted) {
   try {
    std::shared_ptr<stbi_uc> decoded = std::move(*decoded_source);
    pixels.rgb8 = decoded.get();
    source = std::move(decoded);
   } catch (...) { pixels = {.preview_failure = "Prediction decoded source custody allocation failed"}; }
  }
  deliver_prediction(delivery, record, std::move(pixels), annotations, index, readback, std::move(source));
 }
 ++result.processed_images;
 if (delivery.progress) delivery.progress(result.processed_images, total >= result.processed_images ? total : 0U);
}
struct PredictionLane final {
 PredictionLane() : retirement(std::make_shared<mmltk::frameworks::gpu::TerminalCudaRetirementOwner>(16U)) {}
 std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner> retirement;
 std::unique_ptr<PredictionBackend> backend;
 std::unique_ptr<PredictionReadback> readback;
 std::unique_ptr<GpuBatchPreprocessor> preprocessor;
 AnnotationBatch annotations;
 torch::Tensor staging, host;
 std::unique_ptr<mmltk::backend::ml::cuda::NumaHostTensor> host_staging;
 std::unique_ptr<mmltk::backend::imaging::resample::RgbImageResizer> resizer;
 std::unique_ptr<mmltk::backend::ml::cuda::NumaHostTensor> resize_workspace;
 std::vector<PredictionRecord> records;
 std::vector<PredictionPixels> pixels;
 std::vector<DecodedPredictionImage> decoded;
 std::vector<std::shared_ptr<torch::Tensor>> retained_pixels;
 std::size_t total = 0;
 void Begin() {
  records.clear();
  pixels.clear();
  decoded.clear();
  annotations.demand.assign(backend->batch_size(), {});
 }
 void Prepare(int device, std::uint32_t width, std::uint32_t height) {
  bool masks = false, pixels_needed = false;
  for (const auto& demand : annotations.demand) {
   masks = masks || demand.encoded_masks || demand.preview_masks;
   pixels_needed = pixels_needed || demand.pixels_admitted;
  }
  prepare_annotations(annotations, backend->batch_size(), backend->capacity(backend->batch_size(), width, height, masks), width, height, device, masks, pixels_needed, backend->keypoint_capacity());
  for (std::size_t index = 0; index < pixels.size(); ++index) annotations.storage[index].source_region = {.width = pixels[index].width, .height = pixels[index].height};
 }
 void CopyPixels(std::size_t index, const torch::Tensor& source) {
  if (!annotations.demand[index].pixels_admitted) return;
  auto& retained = retained_pixels.at(index);
  if (!retained || retained.use_count() != 1) retained = std::make_shared<torch::Tensor>();
  if (!retained->defined())
   *retained = torch::empty_like(source);
  else
   retained->resize_(source.sizes());
  retained->copy_(source);
  pixels[index].chw = retained->data_ptr<float>();
 }
 void Submit(const torch::Tensor& input, std::uintptr_t stream, const mmltk::backend::data::DatasetLoader* compiled = nullptr) {
  backend->Execute(input, annotations);
  if (compiled)
   for (std::size_t image = 0; image < records.size(); ++image) {
    const auto geometry = compiled->geometry(static_cast<std::uint32_t>(records[image].dataset_index));
    clip_prediction_boxes_(annotations.boxes[image], geometry.offset_x, geometry.offset_y, geometry.offset_x + geometry.resized_width, geometry.offset_y + geometry.resized_height);
   }
  preprocessor->record_consumer(reinterpret_cast<cudaStream_t>(stream));
  if (annotations.storage.front().value_capacity) readback->Enqueue(annotations);
 }
};
std::size_t inference_source_capacity(std::size_t requested, std::size_t population, std::size_t batch) {
 if (!population) return requested;
 return std::min(requested, 1 + (population - 1) / batch);
}
}  // namespace
struct NativeAnalysisLane::State {
 PredictRequest request;
 PredictionBackend backend;
 runtime::AnalysisOutputCapacity capacity;
 explicit State(const RfdetrRuntimeBackendOptions& options)
     : request([&] {
        PredictRequest value;
        static_cast<ModelArtifactRequest&>(value) = options.artifacts;
        value.device_id = options.device;
        value.precision = options.allow_fp16 ? ComputePrecision::Float16 : ComputePrecision::Float32;
        value.max_dets_per_image = options.maximum_detections;
        return value;
       }()), backend(request, [&]{
         auto artifact = resolve_inference_artifact(request, "weights");
         artifact.admission = options.admission;
         return artifact;
        }(), options.command_stream, options.retirement, options.registered_host_operations) {}
};
NativeAnalysisLane::NativeAnalysisLane(const RfdetrRuntimeBackendOptions& options) : state_(std::make_unique<State>(options)) {}
NativeAnalysisLane::~NativeAnalysisLane() = default;
void NativeAnalysisLane::Initialize(std::stop_token stop) {
 auto& backend = state_->backend;
 backend.Initialize(state_->request, stop);
 const auto mask = backend.has_masks() ? backend.resolution() / kSegmentationMaskDownsample : 0U;
 state_->capacity = {static_cast<std::uint32_t>(backend.capacity(1, 1, 1, false)), backend.keypoint_capacity(), mask, mask,
  backend.input_type() == at::kHalf ? runtime::AnalysisElementType::Float16 : runtime::AnalysisElementType::Float32};
}
std::uint32_t NativeAnalysisLane::resolution() const noexcept { return state_->backend.resolution(); }
bool NativeAnalysisLane::half_input() const noexcept { return state_->backend.input_type() == at::kHalf; }
runtime::AnalysisOutputCapacity NativeAnalysisLane::capacity() const noexcept { return state_->capacity; }
void NativeAnalysisLane::Run(const runtime::RuntimeTensorBuffer& buffer, std::span<runtime::AnalysisAnnotationStorage> output, float threshold) {
 auto input = torch::from_blob(buffer.device_data, at::IntArrayRef(buffer.shape.extents.data(), buffer.shape.rank),
    torch::TensorOptions().device(torch::kCUDA, state_->request.device_id).dtype(state_->backend.input_type()));
 state_->backend.ExecuteNative(input, output, {}, state_->backend.has_masks(), threshold);
}
runtime::RuntimeStatus NativeAnalysisLane::Close() noexcept { return state_->backend.Close(); }
struct PredictionSession::State final : std::enable_shared_from_this<PredictionSession::State> {
 std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner> source_retirement = std::make_shared<mmltk::frameworks::gpu::TerminalCudaRetirementOwner>(16U);
 mmltk::frameworks::gpu::TerminalCudaRetirementOwner retirement{1U};
 mmltk::frameworks::gpu::TerminalCudaRetirementLease retirement_lease = mmltk::frameworks::gpu::ReserveTerminalCudaLease(retirement);
 mmltk::frameworks::gpu::TerminalCudaRetirementLease source_lease;
 std::unique_ptr<InferenceLanes> pool;
 std::unique_ptr<mmltk::backend::ml::cuda::NumaHostTensor> delivery_indices;
 std::vector<std::shared_ptr<PredictionLane>> lanes;
 ResolvedInferenceArtifact artifact{};
 std::string preset_name;
 std::uint32_t resolution = 0U;
 std::size_t maximum_detections = 0U, requested_batch = 0U;
 int device = -1, readback_node = -1;
 std::uintptr_t command_stream = 0U;
 CompilationMode compilation_mode = CompilationMode::kNone;
 ComputePrecision precision = ComputePrecision::Float16;
 bool poisoned = false, authority_adopted = false;
 mmltk::frameworks::gpu::PinnedHostBuffer::Operations operations;
 [[nodiscard]] runtime::RuntimeStatus Close() noexcept;
 [[nodiscard]] runtime::RuntimeStatus Fail(runtime::RuntimeStatus status) noexcept {
  poisoned = true;
  if (source_lease) std::move(source_lease).Install(mmltk::frameworks::gpu::TerminalCudaCustody::Share(shared_from_this()), static_cast<cudaError_t>(status));
  return status;
 }
 void Bind(const PredictRequest& options, const ResolvedInferenceArtifact& selected, runtime::BorrowedCommandStream stream, std::stop_token stop, int node, std::size_t population) {
  if (selected.admission) {
   selected.admission->RequireUnchanged(stop);
   if (!selected.admission->Matches(selected.path, options.class_layout_path)) throw std::runtime_error("prediction admission does not match selected artifact");
  }
  const auto requested_resolution = options.resolution > 0 ? static_cast<std::uint32_t>(options.resolution) : 0U;
  const bool reuse = !lanes.empty() && lanes.front()->backend && lanes.front()->backend->class_artifact()->Matches(selected.path, options.class_layout_path) && artifact.kind == selected.kind &&
                     artifact.backend_name == selected.backend_name && artifact.path == selected.path && preset_name == options.preset_name && resolution == requested_resolution &&
                     maximum_detections == options.max_dets_per_image && device == options.device_id && command_stream == stream.native_handle && precision == options.precision &&
                     readback_node == node && compilation_mode == options.compilation_mode && requested_batch == options.batch_size &&
                     lanes.size() == inference_source_capacity(static_cast<std::size_t>(options.lanes), population, lanes.front()->backend->batch_size());
  if (reuse) {
   lanes.front()->backend->class_artifact()->RequireUnchanged(stop);
   return;
  }
  const auto status = Close();
  if (status != runtime::kRuntimeSuccess) throw runtime::CudaOperationError{status, "RF-DETR inference pool rebind"};
  device = options.device_id;
  command_stream = stream.native_handle;
  pool = std::make_unique<InferenceLanes>(device, inference_source_capacity(static_cast<std::size_t>(options.lanes), population, 1));
  delivery_indices = std::make_unique<mmltk::backend::ml::cuda::NumaHostTensor>(device, std::shared_ptr<void>{}, source_retirement, operations);
  lanes.reserve(pool->capacity());
  for (std::size_t index = 0; index < pool->capacity(); ++index) {
   lanes.push_back(std::make_shared<PredictionLane>());
   auto& lane = *lanes.back();
   c10::cuda::CUDAStreamGuard guard(c10::cuda::getStreamFromExternal(reinterpret_cast<cudaStream_t>(pool->stream(index).native_handle), torch_cuda::checked_device_index(device)));
   lane.backend = index == 0 ? std::make_unique<PredictionBackend>(options, selected, pool->stream(index), lane.retirement, operations)
                             : std::make_unique<PredictionBackend>(*lanes.front()->backend, pool->stream(index), lane.retirement);
   if (index == 0)
    lane.backend->Initialize(options, stop);
   else
    lane.backend->Clone(*lanes.front()->backend);
   if (index == 0) {
    lane.backend->class_artifact()->RequireUnchanged(stop);
    pool->RestrictCapacity(inference_source_capacity(static_cast<std::size_t>(options.lanes), population, lane.backend->batch_size()));
    // All lane weight reads follow the completed initial load/freeze.
    pool->ReleaseSource(0);
   }
   const auto batch = lane.backend->batch_size();
   lane.readback = std::make_unique<PredictionReadback>(device, lane.retirement, operations, *delivery_indices);
   lane.preprocessor = std::make_unique<GpuBatchPreprocessor>(static_cast<std::int64_t>(batch), lane.backend->resolution(), lane.backend->resolution(), device, lane.backend->input_type());
   lane.retained_pixels.resize(batch);
  }
  artifact = selected;
  preset_name = options.preset_name;
  resolution = requested_resolution;
  maximum_detections = options.max_dets_per_image;
  precision = options.precision;
  readback_node = node;
  compilation_mode = options.compilation_mode;
  requested_batch = options.batch_size;
 }
 void DeliverOldest(const PredictRequest& options, const PredictionDelivery& delivery, PredictionRunResult& result) {
  const auto index = pool->WaitOldest();
  auto& lane = *lanes[index];
  c10::cuda::CUDAStreamGuard guard(c10::cuda::getStreamFromExternal(reinterpret_cast<cudaStream_t>(pool->stream(index).native_handle), torch_cuda::checked_device_index(device)));
  lane.backend->Settle();
  if (lane.annotations.storage.front().value_capacity) lane.readback->Read(lane.annotations);
  for (std::size_t image = 0; image < lane.records.size(); ++image)
   complete_prediction_record(lane.records[image], image, options, *lane.backend, lane.annotations, *lane.readback, delivery, result, lane.total, lane.pixels[image], lane.retained_pixels[image],
    lane.decoded.empty() ? nullptr : &lane.decoded[image]);
  pool->ReleaseOldest();
 }
 [[nodiscard]] PredictionRunResult RunResolved(const PredictRequest&, const ResolvedInferenceArtifact&, runtime::BorrowedCommandStream, const PredictionDelivery&);
};
PredictionSession::PredictionSession() : state_(std::make_shared<State>()) {}
PredictionSession::~PredictionSession() {
 static_cast<void>(Close());
 if (HasUnsafeCustody()) {
  auto state = std::move(state_);
  auto lease = std::move(state->retirement_lease);
  std::move(lease).Install(mmltk::frameworks::gpu::TerminalCudaCustody::Share(std::move(state)), cudaErrorUnknown);
 }
}
bool PredictionSession::HasUnsafeCustody() const noexcept {
 return state_->poisoned || !state_->source_retirement->admission_open() || std::ranges::any_of(state_->lanes, [](const auto& lane) { return lane && !lane->retirement->admission_open(); });
}
mmltk::backend::ml::runtime::RuntimeStatus PredictionSession::Close() noexcept { return state_->Close(); }
runtime::RuntimeStatus PredictionSession::State::Close() noexcept {
 if (poisoned || !source_retirement->admission_open()) return static_cast<runtime::RuntimeStatus>(cudaErrorUnknown);
 if (!pool && lanes.empty() && !delivery_indices) return runtime::kRuntimeSuccess;
 try {
  mmltk::frameworks::gpu::CudaContextScope context({this, [](void* value) noexcept { static_cast<void>(static_cast<State*>(value)->Fail(cudaErrorUnknown)); }});
  return context.Run([&]() -> runtime::RuntimeStatus {
   if (pool) {
    const auto status = pool->Drain();
    if (status != runtime::kRuntimeSuccess) return Fail(status);
   }
   for (std::size_t index = 0; index < lanes.size(); ++index) {
    auto& lane = lanes[index];
    c10::cuda::CUDAStreamGuard stream_guard(c10::cuda::getStreamFromExternal(reinterpret_cast<cudaStream_t>(pool->stream(index).native_handle), torch_cuda::checked_device_index(device)));
    if (!lane->retirement->admission_open()) { return Fail(static_cast<runtime::RuntimeStatus>(cudaErrorUnknown)); }
    lane->annotations = {};
    if (lane->backend) {
     const auto status = lane->backend->Close();
     if (status != runtime::kRuntimeSuccess) return Fail(status);
    }
    if (lane->readback) {
     const auto status = lane->readback->Close();
     if (status != CUDA_SUCCESS) return Fail(static_cast<runtime::RuntimeStatus>(status));
    }
    lane->host = torch::Tensor{};
    if (lane->host_staging) {
     const auto status = lane->host_staging->ReleaseSettled();
     if (status != CUDA_SUCCESS) return Fail(static_cast<runtime::RuntimeStatus>(status));
    }
    lane->resizer.reset();
    if (lane->resize_workspace) {
     const auto status = lane->resize_workspace->ReleaseSettled();
     if (status != CUDA_SUCCESS) return Fail(static_cast<runtime::RuntimeStatus>(status));
    }
   }
   lanes.clear();
   if (delivery_indices) {
    const auto status = delivery_indices->ReleaseSettled();
    if (status != CUDA_SUCCESS && status != CUDA_ERROR_NOT_READY) return Fail(static_cast<runtime::RuntimeStatus>(status));
    delivery_indices.reset();
   }
   if (pool) {
    const auto status = pool->Close();
    if (status != runtime::kRuntimeSuccess) return Fail(status);
    pool.reset();
   }
   if (!source_retirement->admission_open()) return Fail(static_cast<runtime::RuntimeStatus>(cudaErrorUnknown));
   return runtime::kRuntimeSuccess;
  });
 } catch (...) { return Fail(static_cast<runtime::RuntimeStatus>(cudaErrorUnknown)); }
}
PredictRequest finalize_predict_request(PredictRequest request) {
 validate_predict_request(request);
 const bool compiled = request.source_kind == PredictSourceKind::CompiledDataset;
 if (compiled) { request.compiled_path = std::filesystem::absolute(request.compiled_path); }
 return request;
}
PredictionRunResult run_prediction(const PredictRequest& request) {
 PredictionSession session;
 const auto stream = torch_cuda::current_torch_cuda_stream(request.device_id);
 PredictionJsonWriter writer(request);
 const auto result = session.Run(request, {.native_handle = stream, .valid = true},
  {
   .encoded_masks = true,
   .begin = [&](const auto& summary) { writer.Begin(summary); },
   .completed = [&](const auto& record, auto, const auto&) { writer.Append(record); },
  });
 if (!result.cancelled) writer.Complete();
 return result;
}
PredictionRunResult run_resolved_prediction(const PredictRequest& request, const ResolvedInferenceArtifact& artifact) {
 PredictionSession session;
 const auto stream = torch_cuda::current_torch_cuda_stream(request.device_id);
 return session.RunResolved(request, artifact, {.native_handle = stream, .valid = true});
}
PredictionRunResult PredictionSession::Run(const PredictRequest& request, const runtime::BorrowedCommandStream command_stream, const PredictionDelivery& delivery) {
 const auto options = finalize_predict_request(request);
 return RunResolved(options, resolve_inference_artifact(options, options.backend), command_stream, delivery);
}
PredictionRunResult PredictionSession::RunResolved(
 const PredictRequest& request, const ResolvedInferenceArtifact& artifact, const runtime::BorrowedCommandStream command_stream, const PredictionDelivery& delivery) {
 if (!command_stream) throw std::invalid_argument("RF-DETR prediction command stream is invalid");
 const auto options = finalize_predict_request(request);
 if (HasUnsafeCustody()) throw runtime::CudaOperationError{cudaErrorUnknown, "prediction session has unobservable CUDA custody"};
 PredictionRunResult result;
 if (delivery.stop.stop_requested()) {
  result.cancelled = true;
  return result;
 }
 if (delivery.retirement && delivery.retirement != state_->source_retirement) {
  if (state_->authority_adopted) throw std::invalid_argument("prediction session retirement authority cannot change");
  state_->source_retirement = delivery.retirement;
 }
 state_->authority_adopted = true;
 if (!state_->source_lease) state_->source_lease = mmltk::frameworks::gpu::ReserveTerminalCudaLease(*state_->source_retirement);
 if (state_->lanes.empty()) state_->operations = delivery.registered_host_operations;
 if (HasUnsafeCustody()) throw runtime::CudaOperationError{cudaErrorUnknown, "prediction delivery custody is unproved"};
 struct BoundPredictionCall final {
  State* state;
  const PredictRequest* options;
  const ResolvedInferenceArtifact* artifact;
  runtime::BorrowedCommandStream command_stream;
  PredictionRunResult* result;
  const PredictionDelivery* delivery;
 } call{
  .state = state_.get(),
  // CLEANUP-IGNORE: This prediction session binds its distinct state and result across the Torch CUDA callback
  // ABI.
  .options = &options,
  .artifact = &artifact,
  .command_stream = command_stream,
  .result = &result,
  .delivery = &delivery,
 };
 try {
  torch_cuda::run_on_torch_cuda_stream(options.device_id, command_stream.native_handle, &call, [](void* opaque) {
   auto& bound = *static_cast<BoundPredictionCall*>(opaque);
   *bound.result = bound.state->RunResolved(*bound.options, *bound.artifact, bound.command_stream, *bound.delivery);
  });
 } catch (...) {
  const auto failure = std::current_exception();
  const auto status = state_->Close();
  if (status != runtime::kRuntimeSuccess) throw runtime::CudaOperationError{status, "prediction exceptional retirement"};
  try {
   std::rethrow_exception(failure);
  } catch (const ArtifactPublicationCancelled&) { result.cancelled = true; } catch (const mmltk::frameworks::gpu::CudaContextFailure& error) {
   if (error.terminal()) {
    static_cast<void>(state_->Fail(cudaErrorUnknown));
    throw runtime::CudaOperationError{cudaErrorUnknown, "prediction video caller context"};
   }
   throw;
  } catch (const runtime::CudaOperationError& error) {
   static_cast<void>(state_->Fail(error.status()));
   throw;
  }
 }
 if (HasUnsafeCustody()) throw runtime::CudaOperationError{cudaErrorUnknown, "prediction source teardown"};
 return result;
}
PredictionRunResult PredictionSession::RunAndWrite(const PredictRequest& request, const runtime::BorrowedCommandStream command_stream, const PredictionDelivery& delivery) {
 PredictionJsonWriter writer(request);
 auto combined = delivery;
 combined.encoded_masks = true;
 combined.begin = [&](const auto& summary) {
  writer.Begin(summary);
  if (delivery.begin) delivery.begin(summary);
 };
 combined.completed = [&](const auto& record, auto pixels, const auto& annotations) {
  writer.Append(record);
  if (delivery.completed) delivery.completed(record, pixels, annotations);
 };
 auto result = Run(request, command_stream, combined);
 // This is the operation's completion claim: later Stop cannot invalidate
 // a successfully committed file. Any close/rename error still fails the run.
 result.cancelled = result.cancelled || delivery.stop.stop_requested();
 if (!result.cancelled) writer.Complete();
 return result;
}
PredictionRunResult PredictionSession::State::RunResolved(
 const PredictRequest& options, const ResolvedInferenceArtifact& selected_artifact, runtime::BorrowedCommandStream execution_stream, const PredictionDelivery& delivery) {
 const auto execution = mmltk::frameworks::gpu::resolve_device_execution(options.device_id, mmltk::common::system::NumaTopology::Capture(), options.numa_node, options.cpu_affinity);
 const auto& placement = execution.placement;
 mmltk::common::system::ScopedExecutionPolicy policy({placement.cpus, "predict", 0, placement.numa_node, -10, false});
 std::shared_ptr<mmltk::backend::data::DatasetLoader> loader;
 std::shared_ptr<mmltk::backend::media::video::VideoFileSource> video;
 std::size_t population = 0;
 if (options.source_kind == PredictSourceKind::CompiledDataset) {
  loader = inference_detail::make_loader(options.compiled_path, options.batch_size, options, 2U, source_retirement);
  population = loader->num_images();
 } else if (options.source_kind == PredictSourceKind::ImageFiles)
  population = options.image_inputs.size();
 const auto total = options.limit_images && population ? std::min(options.limit_images, population) : population;
 Bind(options, selected_artifact, execution_stream, delivery.stop, placement.numa_node, total ? total : options.limit_images);
 auto& backend = *lanes.front()->backend;
 const auto batch_size = backend.batch_size();
 auto started = std::chrono::steady_clock::now();
 PredictionRunResult result;
 result.backend_name = backend.name();
 result.artifacts = backend.artifacts();
 result.artifacts.class_layout = backend.class_layout()->record();
 result.candidate_count = backend.candidate_count();
 result.masks_available = backend.has_masks();
 result.class_catalog = backend.class_layout()->catalog();
 result.class_domain = backend.class_layout()->domain();
 result.source_images = loader ? population : 0;
 result.execution = derive_execution_facts(options, 0);
 result.execution.admitted_capacity = pool->capacity();
 result.execution.effective_batch_per_model = result.execution.aggregate_round_images = checked_training_product(batch_size, pool->capacity());
 if (pool->capacity() < static_cast<std::size_t>(options.lanes)) result.execution.limitation = ExecutionLimitation::SourceCapacity;
 const auto cancelled = [&] {
  result.cancelled = true;
  finish_prediction_run(result, started);
  return std::move(result);
 };
 if (options.source_kind == PredictSourceKind::VideoFile) {
  const auto bytes = checked_prediction_extent(3U, sizeof(float), kMaximumPredictionTensorBytes);
  video = std::make_shared<mmltk::backend::media::video::VideoFileSource>(
   options.video_path, mmltk::backend::media::video::VideoFrameCapacity{kMaximumPredictionTensorBytes / bytes}, options.device_id, execution_stream.native_handle, delivery.stop, source_retirement);
  if (delivery.stop.stop_requested()) return cancelled();
  // Container frame counts are advisory, so they never restrict forward capacity.
  if (delivery.media_begin) {
   const auto info = video->media_info();
   if (!info || delivery.stop.stop_requested()) return cancelled();
   delivery.media_begin(*info);
  }
  if (delivery.stop.stop_requested()) return cancelled();
  video->SetAudioConsumer(delivery.audio);
 }
 if (loader && batch_size != options.batch_size) loader = inference_detail::make_loader(options.compiled_path, batch_size, options, 2U, source_retirement);
 if (loader && (loader->image_width() != backend.resolution() || loader->image_height() != backend.resolution()))
  throw std::invalid_argument("compiled dataset resolution does not match RF-DETR artifact");
 struct SourceReaders final {
  State& state;
  std::shared_ptr<mmltk::backend::data::DatasetLoader> loader;
  std::shared_ptr<mmltk::backend::media::video::VideoFileSource> video;
  mmltk::frameworks::gpu::TerminalCudaRetirementLease lease;
  bool settled = false;
  ~SourceReaders() noexcept {
   if (settled) return;
   const auto status = state.pool->Drain();
   if (status == runtime::kRuntimeSuccess) return;
   // This guard runs before the source local is destroyed, including failure
   // between an asynchronous raw-frame read and its source completion event.
   if (loader) {
    try {
     loader->stop_workers();
    } catch (...) {}
   }
   std::shared_ptr<void> source = loader ? std::static_pointer_cast<void>(std::move(loader)) : std::static_pointer_cast<void>(std::move(video));
   if (source) std::move(lease).Install(mmltk::frameworks::gpu::TerminalCudaCustody::Share(std::move(source)), static_cast<cudaError_t>(status));
   static_cast<void>(state.Fail(status));
  }
 } source_readers{*this, loader, video, mmltk::frameworks::gpu::ReserveTerminalCudaLease(*source_retirement)};
 if (delivery.admitted) delivery.admitted(result.execution);
 if (delivery.begin) delivery.begin(result);
 if (loader) {
  started = std::chrono::steady_clock::now();
  loader->begin_epoch();
 }
 std::size_t admitted = 0;
 bool ended = false;
 const auto cuda = torch::TensorOptions().dtype(at::kFloat).device(torch::kCUDA, options.device_id);
 while (!ended && !delivery.stop.stop_requested() && (!total || admitted < total) && (!options.limit_images || admitted < options.limit_images)) {
  if (pool->pending() == pool->capacity()) DeliverOldest(options, delivery, result);
  if (delivery.stop.stop_requested()) break;
  const auto index = pool->Admit();
  auto& lane = *lanes[index];
  lane.Begin();
  lane.total = total;
  const auto stream = pool->stream(index);
  c10::cuda::CUDAStreamGuard stream_guard(c10::cuda::getStreamFromExternal(reinterpret_cast<cudaStream_t>(stream.native_handle), torch_cuda::checked_device_index(device)));
  torch::Tensor input;
  if (loader) {
   DatasetBatchLease lease(loader, stream.native_handle, source_retirement);
   mmltk::backend::data::Batch batch{};
   if (!loader->next_batch(batch, delivery.stop)) {
    ended = true;
    break;
   }
   lease.Adopt(batch);
   loader->wait_batch(batch);
   if (delivery.stop.stop_requested()) {
    lease.Release();
    break;
   }
   const auto active = std::min(batch.num_images, total - admitted);
   for (std::size_t image = 0; image < active; ++image) {
    const auto dataset_index = batch.image_indices[image];
    if (!loader->eligible(dataset_index)) throw std::runtime_error("RF-DETR dataset image index is out of range");
    lane.records.push_back({.dataset_index = dataset_index, .image_id = static_cast<std::int64_t>(dataset_index) + 1, .source_name = std::to_string(dataset_index)});
    const auto geometry = loader->geometry(dataset_index);
    const auto& original_image = loader->image_entry(dataset_index);
    const auto sx = static_cast<double>(original_image.original_width) / geometry.resized_width;
    const auto sy = static_cast<double>(original_image.original_height) / geometry.resized_height;
    lane.records.back().original_transform = {sx, sy, -static_cast<double>(geometry.offset_x) * sx, -static_cast<double>(geometry.offset_y) * sy};
    lane.pixels.push_back({.width = loader->image_width(), .height = loader->image_height(), .device = device, .stream = stream.native_handle});
    lane.annotations.demand[image] = prediction_demand(options, backend, delivery, lane.records.back(), loader->image_width(), loader->image_height());
    if (lane.annotations.demand[image].pixels_admitted) {
     auto source = torch::from_blob(const_cast<float*>(batch.device_images + image * loader->image_stride() / sizeof(float)), {3, loader->image_height(), loader->image_width()}, cuda);
     lane.CopyPixels(image, source);
    }
   }
   auto active_batch = batch;
   active_batch.num_images = active;
   input = lane.preprocessor->run(active_batch, static_cast<std::int64_t>(batch_size));
   // This event precedes all inference, and metadata/pixels now belong to the
   // lane. Returning a source credit never waits for a model forward.
   pool->ReleaseSource(index);
   lease.Release();
   lane.Prepare(device, loader->image_width(), loader->image_height());
  } else {
   const auto input_resolution = static_cast<int>(backend.resolution());
   if (!lane.staging.defined()) lane.staging = torch::empty({static_cast<std::int64_t>(batch_size), 3, input_resolution, input_resolution}, cuda);
   for (std::size_t image = 0; image < batch_size && !delivery.stop.stop_requested(); ++image) {
    const auto source_index = admitted + image;
    if ((total && source_index >= total) || (options.limit_images && source_index >= options.limit_images)) break;
    if (video) {
     if (delivery.before_source && !delivery.before_source()) {
      ended = true;
      break;
     }
     auto frame = video->Next();
     if (!frame) {
      ended = true;
      break;
     }
     const auto known = video->frame_count();
     lane.total = options.limit_images && known ? std::min<std::size_t>(known, options.limit_images) : known;
     if (delivery.decoded) delivery.decoded(frame->index + 1, lane.total >= frame->index + 1 ? lane.total : 0);
     if (delivery.before_frame && !delivery.before_frame(frame->presentation_seconds, video->frames_per_second())) {
      ended = true;
      break;
     }
     lane.records.push_back({.dataset_index = static_cast<std::int64_t>(frame->index), .image_id = static_cast<std::int64_t>(frame->index + 1), .source_name = options.video_path.string()});
     lane.pixels.push_back({.width = frame->width, .height = frame->height, .device = device, .stream = stream.native_handle, .timing = frame->timing});
     lane.annotations.demand[image] = prediction_demand(options, backend, delivery, lane.records.back(), frame->width, frame->height);
     pool->WaitSource(index, execution_stream);
     const auto source = torch::from_blob(const_cast<float*>(frame->chw), {1, 3, frame->height, frame->width}, cuda);
     auto resized = lane.staging.narrow(0, image, 1);
     at::upsample_bilinear2d_out(resized, source, {input_resolution, input_resolution}, false);
     lane.CopyPixels(image, source[0]);
     pool->ReleaseSource(index, execution_stream);
    } else {
     if (!lane.host.defined()) {
      lane.host_staging = std::make_unique<mmltk::backend::ml::cuda::NumaHostTensor>(device, std::shared_ptr<void>{}, lane.retirement, operations);
      lane.host = lane.host_staging->view({static_cast<std::int64_t>(batch_size), 3, input_resolution, input_resolution}, at::kFloat);
     }
     if (!lane.resizer) {
      lane.resizer = std::make_unique<mmltk::backend::imaging::resample::RgbImageResizer>(1);
      lane.resize_workspace = std::make_unique<mmltk::backend::ml::cuda::NumaHostTensor>(device, std::shared_ptr<void>{}, lane.retirement, operations);
     }
     const auto& source = options.image_inputs[source_index];
     int width = 0, height = 0, channels = 0;
     lane.decoded.emplace_back(stbi_load(source.image_path.c_str(), &width, &height, &channels, 3), &stbi_image_free);
     auto* pixels = lane.decoded.back().get();
     if (!pixels || width <= 0 || height <= 0) throw std::runtime_error("failed to decode RF-DETR prediction image: " + source.image_path.string());
     lane.records.push_back(
      {.dataset_index = static_cast<std::int64_t>(source_index),
       .image_id = source.image_id ? source.image_id : static_cast<std::int64_t>(source_index + 1),
       .source_name = source.source_name.empty() ? source.image_path.string() : source.source_name});
     lane.pixels.push_back({.width = static_cast<std::uint32_t>(width), .height = static_cast<std::uint32_t>(height), .device = device, .stream = stream.native_handle});
     lane.annotations.demand[image] = prediction_demand(options, backend, delivery, lane.records.back(), width, height);
     using namespace mmltk::backend::imaging::resample;
     const auto plan = RgbImageResizer::workspace_plan(width, height, input_resolution, input_resolution, ImageResizeMode::Stretch, false, RgbPixelFormat::RGB8, nullptr, options.resize_method);
     // Each lane retains its registered high-water scratch. CPU tensor views
     // and opaque Torch temporaries retire synchronously before the next image;
     // the separate host batch stays pinned until its H2D reader settles.
     auto scratch = plan.bytes() ? lane.resize_workspace->view({mmltk::common::math::checked_cast<std::int64_t>(plan.bytes(), "prediction resize storage overflow")}, at::kByte) : torch::Tensor{};
     lane.resizer->prepare(plan, plan.bytes() ? std::span(reinterpret_cast<std::byte*>(scratch.data_ptr<std::uint8_t>()), plan.bytes()) : std::span<std::byte>{});
     const auto target_row = static_cast<std::size_t>(input_resolution) * sizeof(float);
     const auto target_plane = target_row * input_resolution;
     lane.resizer->resize_to_planar({pixels, {static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height), std::size_t(width) * 3, 0, std::size_t(width) * height * 3, RgbPixelFormat::RGB8}},
      {lane.host[image].data_ptr<float>(),
       {static_cast<std::uint32_t>(input_resolution), static_cast<std::uint32_t>(input_resolution), target_row, target_plane, target_plane * 3, RgbPixelFormat::PlanarUnitSrgbF32}},
      ImageResizeMode::Stretch);
    }
   }
   if (lane.records.empty()) {
    ended = true;
    break;
   }
   if (!video) lane.staging.narrow(0, 0, lane.records.size()).copy_(lane.host.narrow(0, 0, lane.records.size()), true);
   input = lane.preprocessor->run({.num_images = lane.records.size(), .device_images = lane.staging.data_ptr<float>()}, static_cast<std::int64_t>(batch_size));
   pool->ReleaseSource(index);
   std::uint32_t width = 0, height = 0;
   for (const auto& pixels : lane.pixels) {
    width = std::max(width, pixels.width);
    height = std::max(height, pixels.height);
   }
   lane.Prepare(device, width, height);
  }
  lane.Submit(input, stream.native_handle, loader.get());
  pool->Submitted(index);
  admitted += lane.records.size();
 }
 // An EOF/Stop may leave a reserved, unsubmitted final slot. It has no output;
 // settle only the ordered submitted prefix, then retire the partial source work.
 while (pool->pending()) {
  const auto lane_index = (admitted - result.processed_images);
  if (!lane_index) break;
  DeliverOldest(options, delivery, result);
 }
 const auto drained = pool->Drain();
 if (drained != runtime::kRuntimeSuccess) throw runtime::CudaOperationError{drained, "drain inference pool"};
 source_readers.settled = true;
 result.cancelled = delivery.stop.stop_requested();
 finish_prediction_run(result, started);
 return result;
}
struct PredictionJsonWriter::State final {
 PredictRequest request;
 std::filesystem::path temporary;
 std::ofstream stream;
 std::shared_ptr<const mmltk::backend::data::catalog::ClassCatalog> class_catalog;
 bool first = true;
 bool begun = false;
 bool committed = false;
};
PredictionJsonWriter::PredictionJsonWriter(const PredictRequest& request) : state_(std::make_unique<State>()) {
 if (request.output_path.empty()) throw std::invalid_argument("prediction JSON requires an output path");
 state_->request = request;
}
PredictionJsonWriter::~PredictionJsonWriter() {
 try {
  if (state_->stream.is_open()) state_->stream.close();
 } catch (...) {}
 if (!state_->temporary.empty() && !state_->committed) {
  std::error_code error;
  std::filesystem::remove(state_->temporary, error);
 }
}
void PredictionJsonWriter::Begin(const PredictionRunResult& result) {
 if (state_->request.output_path.empty()) return;
 if (state_->begun) throw std::logic_error("prediction JSON was already started");
 static std::atomic<std::uint64_t> sequence{0U};
 state_->temporary = state_->request.output_path.string() + ".tmp." + std::to_string(::getpid()) + "." + std::to_string(++sequence);
 state_->stream.exceptions(std::ios::badbit | std::ios::failbit);
 state_->stream.open(state_->temporary);
 state_->class_catalog = result.class_catalog;
 nlohmann::json output = {
  {"source_kind", predict_source_kind_name(state_->request.source_kind)},
  {"model_kind", result.artifacts.input_kind},
  {"model_path", result.artifacts.input_path.string()},
  {"preset_name", result.artifacts.config.preset_name},
  {"backend", result.backend_name},
  {"mask_rle_encoding", "row_major_start_length"},
  {"class_domain", result.class_domain == mmltk::backend::data::catalog::ClassReferenceDomain::Foreground ? "foreground" : "raw_output_slot"},
  {"class_layout", nlohmann::json::parse(encode_class_layout(result.artifacts.class_layout))},
 };
 if (state_->request.source_kind == PredictSourceKind::CompiledDataset) {
  output["compiled_path"] = state_->request.compiled_path.string();
 } else if (state_->request.source_kind == PredictSourceKind::VideoFile) {
  output["video_path"] = state_->request.video_path.string();
 } else {
  output["input_image_count"] = state_->request.image_inputs.size();
 }
 if (!result.artifacts.weights_path.empty()) { output["weights_path"] = result.artifacts.weights_path.string(); }
 if (!result.artifacts.onnx_path.empty()) { output["onnx_path"] = result.artifacts.onnx_path.string(); }
 if (!result.artifacts.tensorrt_path.empty()) { output["tensorrt_path"] = result.artifacts.tensorrt_path.string(); }
 auto prefix = output.dump();
 prefix.pop_back();
 state_->stream << prefix << ",\"records\":[";
 state_->begun = true;
}
void PredictionJsonWriter::Append(const PredictionRecord& record) {
 if (state_->request.output_path.empty()) return;
 if (!state_->begun || state_->committed) throw std::logic_error("prediction JSON is not writable");
 if (!state_->first) state_->stream << ',';
 state_->stream << prediction_record_json(record, state_->class_catalog.get()).dump();
 state_->first = false;
}
void PredictionJsonWriter::Complete() {
 if (state_->request.output_path.empty()) return;
 if (!state_->begun || state_->committed) throw std::logic_error("prediction JSON is not open");
 state_->stream << "]}\n";
 state_->stream.close();
 std::filesystem::rename(state_->temporary, state_->request.output_path);
 state_->committed = true;
}
void print_prediction_summary(const PredictRequest&, const PredictionRunResult& result) {
 std::cout << result.backend_name << ": " << result.processed_images << " images, " << result.timing.img_per_s << " img/s\n";
}
}  // namespace mmltk::backend::models::rfdetr
