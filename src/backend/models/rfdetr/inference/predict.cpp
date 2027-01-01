module;
#include "backend/data/catalog/class_catalog.h"
#include "backend/data/compiled/compiled_dataset.h"
#include "backend/data/loading/compiled_transfer.h"
#include "frameworks/gpu/memory/pinned_host_buffer.h"
#include <stop_token>
#include <string_view>
#include "runtime/runtime_input.h"
#include <c10/cuda/CUDAGuard.h>
#include <ATen/cuda/CUDAContext.h>
#include "backend/models/rfdetr/core/evaluator.h"
#include "backend/models/rfdetr/core/class_artifact.h"
#include "backend/models/rfdetr/core/artifact_publication.h"
#include "frameworks/gpu/cuda/cuda_context_scope.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include "backend/ml/cuda/numa_host_tensor.h"
#include "backend/ml/cuda/torch_cuda_utils.h"
#include <cuda_runtime.h>
#include <c10/cuda/CUDAStream.h>
#include "common/system/execution_policy.h"
#include "common/math/checked_arithmetic.h"
#include "frameworks/gpu/cuda/device_execution.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "backend/models/rfdetr/core/dataset_batch_lease.h"
#include "backend/models/rfdetr/core/inference_lanes.h"
#include <algorithm>
#include <functional>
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
#include "backend/models/rfdetr/core/detection_types.h"
#include "backend/models/rfdetr/core/sample_output.h"
#include "backend/models/rfdetr/core/postprocess.h"
#include "backend/models/rfdetr/core/keypoint_layout.h"
#include "backend/ml/torch/scalar_type.h"
#include "backend/data/loading/dataset_loader.h"
#include "backend/imaging/mask_rle_text.h"
#include "backend/imaging/resample/image_resize.h"
#include "backend/ml/runtime/analysis_storage.h"
#include "backend/ml/runtime/backend_factory.h"
#include "backend/ml/runtime/tensorrt_runtime.h"
#include "backend/models/rfdetr/contract/artifacts.h"
#include "backend/models/rfdetr/contract/workflow_requests.h"
#include "backend/models/rfdetr/core/evaluation.h"
#include "backend/models/rfdetr/core/detection/detail/mask_pack_cuda.h"
#include "prediction_delivery.h"
#include "backend/models/rfdetr/core/model_info.h"
#include "stb_image.h"
#include "backend/models/rfdetr/core/gpu_batch_preprocessor.h"
#include "analysis/analysis_delivery.h"
#include "prediction/prediction_capacity.h"
#include "runtime/native_inference_lane.h"
#include "backend/models/rfdetr/contract/prediction_limits.h"
#include "prediction/prediction_raw_preparation.h"
#include "backend/media/video/video_file_source.h"
#include <ATen/ops/upsample_bilinear2d.h>
#include <ATen/ops/index_select.h>
#include <torch/types.h>
#include "backend/models/rfdetr/core/runtime.h"
module mmltk.backend.models.rfdetr.inference.prediction;
// CLEANUP-IGNORE: This inference implementation imports the concrete owners used by its typed prediction boundary.
import mmltk.backend.ml.cuda.torch_scope;
import mmltk.backend.models.rfdetr.core.dataset_limit_resolution;
import mmltk.backend.models.rfdetr.inference.loader;

namespace mmltk::backend::models::rfdetr {
/// Runtime tensor, backend and annotation interfaces used for prediction.
namespace runtime = mmltk::backend::ml::runtime;
/// Torch CUDA execution and NUMA host staging utilities.
namespace torch_cuda = mmltk::backend::ml::cuda;

namespace {
/// Records elapsed wall time and throughput based on processed images, avoiding division by zero.
void finish_prediction_run(PredictionRunResult& result,
                           const std::chrono::steady_clock::time_point started) noexcept {
  const auto seconds =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
  result.timing = {
    .seconds = seconds,
    .img_per_s = seconds > 0.0 ? static_cast<double>(result.processed_images) / seconds : 0.0,
    .images = result.processed_images,
  };
}

/// Returns the serialized source category or rejects an invalid prediction source.
[[nodiscard]] const char* predict_source_kind_name(const PredictSourceKind kind) {
  switch (kind) {
    case PredictSourceKind::CompiledDataset:
      return "compiled_dataset";
    case PredictSourceKind::ImageFiles:
      return "image_files";
    case PredictSourceKind::VideoFile:
      return "video_file";
  }
  throw std::invalid_argument("invalid RF-DETR prediction source kind");
}

/// Serializes a mask’s run pairs as text, rejecting more than the supported number of runs.
[[nodiscard]] std::string encode_mask_rle(const EncodedMask& mask) {
  std::string encoded;
  if (mask.runs.size() > kMaximumPredictionMaskRuns)
    throw std::invalid_argument("RF-DETR RLE text exceeds supported capacity");
  encoded.reserve(mask.runs.size() * 22U);
  for (const auto& [start, length] : mask.runs)
    imaging::append_mask_rle_run(encoded, start, length);
  return encoded;
}

/// Serializes detections with numeric fallback labels and converts named joints to original pixels,
/// rejecting absent or incompatible joint schemas.
[[nodiscard]] nlohmann::json prediction_record_json(
    const PredictionRecord& record, const mmltk::backend::data::catalog::ClassCatalog* catalog) {
  const auto class_names = catalog ? catalog->names() : std::span<const std::string>{};
  nlohmann::json detections = nlohmann::json::array();
  for (const Prediction& prediction : record.detections) {
    const int class_index = prediction.class_reference;
    std::string label = std::to_string(prediction.class_reference);
    if (prediction.class_domain ==
            mmltk::backend::data::catalog::ClassReferenceDomain::Foreground &&
        class_index >= 0 && static_cast<std::size_t>(class_index) < class_names.size()) {
      label = class_names[static_cast<std::size_t>(class_index)];
    }
    nlohmann::json detection = {
      {"label", std::move(label)},
      {"score", prediction.score},
      {"xyxy", prediction.bbox_xyxy},
    };
    if (!prediction.keypoints.empty()) {
      if (!catalog || prediction.class_domain !=
                          mmltk::backend::data::catalog::ClassReferenceDomain::Foreground)
        throw std::invalid_argument("named keypoint JSON requires a semantic catalog");
      const auto& schema = catalog->keypoints(prediction.class_reference);
      if (schema.names.size() != prediction.keypoints.size())
        throw std::invalid_argument("keypoint JSON schema disagrees with prediction");
      const auto& transform = record.original_transform;
      detection["keypoint_space"] = "original_image_pixels";
      auto& joints = detection["keypoints"] = nlohmann::json::array();
      for (std::size_t index = 0; index < prediction.keypoints.size(); ++index) {
        const auto point = map_prediction_keypoint(prediction.keypoints[index], transform[0],
                                                   transform[1], transform[2], transform[3]);
        joints.push_back({{"name", schema.names[index]},
                          {"xy", {point.x, point.y}},
                          {"confidence", point.confidence},
                          {"precision_cholesky", point.precision_cholesky},
                          {"covariance", keypoint_covariance(point)}});
      }
    }
    if (prediction.has_mask) {
      detection["mask_rle"] = encode_mask_rle(prediction.mask);
    }
    detections.push_back(std::move(detection));
  }
  nlohmann::json payload = {
    {"dataset_index", record.dataset_index},
    {"image_id", record.image_id},
    {"detections", std::move(detections)},
  };
  if (!record.source_name.empty()) {
    payload["source_name"] = record.source_name;
  }
  return payload;
}

/// Combines delivery-wide options and per-record requests with model and pixel limits.
struct ResolvedPredictionDemand final {
  /// Indicates a receiver requested original or preview pixel access.
  bool pixels_requested = false;
  /// Indicates the requested pixels pass the applicable extent policy.
  bool pixels_admitted = false;
  /// Requests mask encoding for semantic records on a mask-capable backend.
  bool encoded_masks = false;
  /// Requests mask planes for an admitted visual result.
  bool preview_masks = false;

  /// Reports whether either semantic or visual delivery requires mask inference.
  [[nodiscard]] bool masks() const noexcept { return encoded_masks || preview_masks; }
};

/// Schema-derived slot containing predicted corner coordinates.
constexpr auto kBoxes = prediction_plane_index(^^PostprocessedSelection::boxes);
/// Schema-derived slot containing class references.
constexpr auto kLabels = prediction_plane_index(^^PostprocessedSelection::labels);
/// Schema-derived slot containing selected confidence scores.
constexpr auto kScores = prediction_plane_index(^^PostprocessedSelection::scores);
/// Fixed array ordered by the mandatory annotation plane schema.
template <class T>
using PredictionPlanes = std::array<T, kRequiredPredictionPlanes.size()>;

/// Holds model selections and writable result planes for one inference batch.
struct AnnotationBatch final {
  /// Device tensors receiving required output planes.
  PredictionPlanes<torch::Tensor> planes;
  /// Filtered tensors backing current-frame annotation delivery.
  PredictionPlanes<torch::Tensor> compact;
  /// Device mask data retained for requested products.
  torch::Tensor masks;
  /// Predicted joint values for the batch.
  torch::Tensor keypoints;
  /// Number of usable joints per selected prediction.
  torch::Tensor keypoint_counts;
  /// Filtered joint values accompanying compact visual results.
  torch::Tensor compact_keypoints;
  /// Joint counts aligned with the filtered keypoint tensor.
  torch::Tensor compact_keypoint_counts;
  /// Per-image descriptors exposing writable portions of the batch.
  std::vector<runtime::AnalysisAnnotationStorage> storage;
  /// Postprocessed Torch selections retained for downstream conversion.
  std::vector<PostprocessedSelection> selections;
  /// Runtime buffer views and ownership retained across asynchronous execution.
  std::vector<RfdetrOutputSelection> runtime_selections;
  /// Combines mask demand across all submitted images.
  bool want_masks = false;
  /// Resolved delivery requirements indexed by source image.
  std::vector<ResolvedPredictionDemand> demand;
  /// Diagnostic for a contained failure preparing optional raw results.
  std::string preview_failure;
};

/// Owns one prediction lane's native or deployed backend and pending submission.
class PredictionBackend final {
public:
  /// Records the selected artifact, stream, batch request and retirement authority before
  /// initialization.
  PredictionBackend(const PredictRequest& options, ResolvedInferenceArtifact artifact,
                    const runtime::BorrowedCommandStream command_stream,
                    std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner> retirement,
                    mmltk::frameworks::gpu::PinnedHostBuffer::Operations operations)
      : retirement_(std::move(retirement)),
        operations_(operations),
        artifact_(std::move(artifact)),
        maximum_detections_(options.max_dets_per_image),
        device_(options.device_id),
        command_stream_(command_stream),
        requested_batch_(options.batch_size) {}

  /// Validates candidate demand and installs the selected execution path with its source proof.
  void Initialize(const PredictRequest& options, std::stop_token stop) {
    if (maximum_detections_ != 0)
      validate_prediction_candidates(maximum_detections_);
    switch (artifact_.kind) {
      case InferenceArtifactKind::Weights: {
        native_ = std::make_unique<NativeInferenceLane>(device_, command_stream_, retirement_,
                                                        operations_, artifact_.selection.proof);
        native_->Initialize(
            artifact_.path, options,
            {maximum_detections_, requested_batch_, options.compilation_mode, options.precision},
            stop);
        artifact_.selection.proof = native_->class_artifact();
        return;
      }
      case InferenceArtifactKind::Onnx:
      case InferenceArtifactKind::TensorRt:
        break;
      default:
        throw std::invalid_argument("invalid RF-DETR inference artifact kind");
    }
    if (!artifact_.selection.proof)
      artifact_.selection.proof = std::make_shared<const ClassArtifactAdmission>(
          artifact_.path, options.class_layout_path, nullptr, stop);
    artifacts_ = describe_inference_artifact(options, artifact_, options.resolution, stop);
    if (maximum_detections_ == 0)
      maximum_detections_ = artifacts_.config.num_select;
    runtime_ = install_rfdetr_runtime_backend(
        artifact_, options,
        {
          .device = options.device_id,
          .command_stream = command_stream_,
          .static_resolution =
              options.resolution > 0 ? static_cast<std::uint32_t>(options.resolution) : 0U,
          .maximum_detections = maximum_detections_,
          .save_compiled_model_path = {},
          .stop = stop,
          .retirement = retirement_,
          .registered_host_operations = operations_,
        });
    runtime_->CompleteArtifacts(artifacts_);
  }

  /// Copies the source lane's configuration onto a new stream without sharing mutable execution
  /// state.
  PredictionBackend(const PredictionBackend& source, runtime::BorrowedCommandStream stream,
                    std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner> retirement)
      : retirement_(std::move(retirement)),
        operations_(source.operations_),
        artifact_(source.artifact_),
        artifacts_(source.artifacts_),
        maximum_detections_(source.maximum_detections_),
        device_(source.device_),
        command_stream_(stream),
        requested_batch_(source.requested_batch_) {}

  /// Creates independent native or runtime execution state from a verified source lane.
  void Clone(const PredictionBackend& source, std::stop_token stop) {
    if (source.native_) {
      native_ = std::make_unique<NativeInferenceLane>(
          device_, command_stream_, retirement_, operations_, source.native_->class_artifact());
      source.RequireSourcesUnchanged(stop);
      native_->Clone(*source.native_);
      RequireSourcesUnchanged(stop);
    } else
      runtime_ = source.runtime_->MakeLane(command_stream_, retirement_, stop);
  }

  /// Attempts backend retirement when the lane leaves scope.
  ~PredictionBackend() { static_cast<void>(Close()); }

  /// Uses a positive static runtime batch when present and otherwise returns requested capacity.
  [[nodiscard]] std::size_t batch_size() const {
    if (runtime_ && runtime_->model_info().input.shape.extents[0] > 0)
      return static_cast<std::size_t>(runtime_->model_info().input.shape.extents[0]);
    return requested_batch_;
  }

  /// Releases any pending runtime submission after its work has completed.
  void Settle() {
    if (runtime_)
      runtime_->ReleaseAfterCompletion(pending_);
  }

  /// Verifies runtime sources or the original native selection before further use.
  void RequireSourcesUnchanged(std::stop_token stop) const {
    if (runtime_)
      runtime_->RequireSourcesUnchanged(stop);
    else
      artifact_.selection.RequireUnchanged(stop);
  }

  /// Checks path, input type, deployment, descriptor and source stability before reusing an
  /// installed backend.
  [[nodiscard]] bool Matches(const ResolvedInferenceArtifact& selected,
                             const std::filesystem::path& descriptor, std::stop_token stop) const {
    if (artifact_.kind != selected.kind || artifact_.input_kind() != selected.input_kind() ||
        artifact_.path != selected.path || artifact_.deployment != selected.deployment ||
        class_artifact()->descriptor_path() !=
            (descriptor.empty() ? std::filesystem::path{} : std::filesystem::absolute(descriptor)))
      return false;
    return runtime_
               ? runtime_->sources_match(stop)
               : artifact_.selection.SourcesMatch(stop, ArtifactEvidence::Verification::Locked);
  }

  /// Borrows the admitted proof linking selected model bytes to class information.
  [[nodiscard]] const std::shared_ptr<const ClassArtifactAdmission>& class_artifact()
      const noexcept {
    return artifact_.selection.proof;
  }

  /// Returns the backend spelling for the resolved inference artifact.
  [[nodiscard]] std::string_view name() const { return artifact_.backend_name(); }

  /// Returns the admitted model's input edge length in pixels.
  [[nodiscard]] std::uint32_t resolution() const noexcept {
    return static_cast<std::uint32_t>(artifacts().config.resolution);
  }

  /// Chooses half or float runtime storage or the initialized native input dtype.
  [[nodiscard]] at::ScalarType input_type() const noexcept {
    if (runtime_ &&
        runtime_->model_info().input.element_type == runtime::RuntimeElementType::Float16) {
      return at::kHalf;
    }
    return native_ ? native_->input_type() : at::kFloat;
  }

  /// Reports mask support from the native configuration or runtime output contract.
  [[nodiscard]] bool has_masks() const noexcept {
    return native_ ? native_->artifacts().config.has_masks() : runtime_->has_masks();
  }

  /// Bounds candidate storage by model geometry, eligible classes, batch size and requested mask
  /// extents.
  [[nodiscard]] std::size_t capacity(std::size_t batch, std::uint32_t width, std::uint32_t height,
                                     bool masks) const {
    return PredictionCapacity::Resolve(candidate_count(), batch, artifacts().config.num_queries,
                                       artifacts().config.num_classes, width, height, masks,
                                       class_layout()->eligible_count())
        .candidates;
  }

  /// Returns the supported number of joints per candidate.
  [[nodiscard]] std::uint32_t keypoint_capacity() const noexcept {
    return native_ ? native_->analysis_capacity().joints : runtime_->analysis_capacity().joints;
  }

  /// Returns the native prediction budget or selected runtime limit.
  [[nodiscard]] std::size_t candidate_count() const noexcept {
    return native_ ? native_->candidate_count() : maximum_detections_;
  }

  /// Borrows the model configuration resolved by the active backend.
  [[nodiscard]] const ResolvedModelArtifacts& artifacts() const noexcept {
    return native_ ? native_->artifacts() : artifacts_;
  }

  /// Returns the shared class layout used to interpret output references.
  [[nodiscard]] const std::shared_ptr<const ResolvedClassLayout>& class_layout() const noexcept {
    return native_ ? native_->class_layout() : runtime_->class_layout();
  }

  /// Submits one tensor batch and retains runtime results or native selections for subsequent
  /// readback.
  void Execute(const torch::Tensor& input, AnnotationBatch& annotations) {
    if (runtime_) {
      pending_.emplace(runtime_->Run(input_buffer(input), annotations.storage,
                                     annotations.runtime_selections, annotations.want_masks));
      for (std::size_t index = 0; index < annotations.runtime_selections.size(); ++index) {
        const auto& selected = annotations.runtime_selections[index];
        if (selected.query_indices.device_data == nullptr) {
          annotations.selections[index] = {};
          continue;
        }
        const auto options = input.options();
        auto& destination = annotations.selections[index];
        destination = {.query_indices = runtime_view(selected.query_indices, options)};
        if (selected.keypoints) {
          destination.keypoints = runtime_view(*selected.keypoints, options);
          destination.keypoint_counts = runtime_view(*selected.keypoint_counts, options);
        }
        if (annotations.want_masks && selected.mask_logits)
          destination.mask_logits = runtime_view(*selected.mask_logits, options);
      }
      return;
    }
    native_->Run(input, annotations.storage, annotations.selections, annotations.want_masks, 0.0F);
  }

  /// Closes active owners in order, returning the first retirement failure without discarding that
  /// owner.
  [[nodiscard]] runtime::RuntimeStatus Close() noexcept {
    if (runtime_) {
      const auto status = runtime_->Close();
      if (status != runtime::kRuntimeSuccess)
        return status;
      pending_.reset();
      runtime_.reset();
    }
    if (native_) {
      const auto status = native_->Close();
      if (status != runtime::kRuntimeSuccess)
        return status;
      native_.reset();
    }
    return runtime::kRuntimeSuccess;
  }

private:
  /// Shared terminal custody for work that cannot be safely released.
  std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner> retirement_;
  /// Registration operations passed to lane-owned host buffers.
  mmltk::frameworks::gpu::PinnedHostBuffer::Operations operations_;
  /// Selected execution artifact with its deployment and source evidence.
  ResolvedInferenceArtifact artifact_;
  /// Runtime model description completed after installation.
  ResolvedModelArtifacts artifacts_;
  /// Deployed inference path used for non-native execution.
  std::shared_ptr<RfdetrRuntimeBackend> runtime_;
  /// Native weight execution lane when selected.
  std::unique_ptr<NativeInferenceLane> native_;
  /// Configured per-image limit for runtime postprocessing.
  std::size_t maximum_detections_ = 0U;
  /// CUDA ordinal shared by execution and readback.
  int device_ = 0;
  /// Borrowed stream assigned to this prediction lane.
  runtime::BorrowedCommandStream command_stream_{};
  /// Requested batch extent used unless a runtime requires a fixed value.
  std::size_t requested_batch_ = 1;
  /// Outstanding submission retained until execution completion.
  std::optional<runtime::RuntimeSubmission> pending_;
};

/// Binds required batch planes and optional preview joints, recording mask demand for later
/// materialization.
void prepare_annotations(AnnotationBatch& result, std::size_t batch, std::size_t capacity,
                         std::uint32_t width, std::uint32_t height, int device, bool masks,
                         bool raw_preview, std::uint32_t joints) {
  const auto cuda =
      torch::TensorOptions().device(torch::kCUDA, static_cast<c10::DeviceIndex>(device));
  /// Runtime annotation descriptor filled for each image.
  using Storage = runtime::AnalysisAnnotationStorage;
  const runtime::AnalysisOutputCapacity limits{
    mmltk::common::math::checked_cast<std::uint32_t>(capacity, "prediction annotation capacity"),
    raw_preview ? joints : 0};
  result.want_masks = masks;
  result.preview_failure.clear();
  result.selections.resize(batch);
  result.runtime_selections.assign(batch, {});
  result.storage.assign(batch, Storage{.source_region = {.width = width, .height = height},
                                       .value_capacity = capacity,
                                       .keypoint_capacity = limits.joints});
  const auto prepare = [&]<std::meta::info Member>(torch::Tensor& tensor) {
    constexpr auto rule = runtime::analysis_plane_rule<Member>;
    const auto plane = rule.describe(limits);
    if constexpr (rule.head == runtime::AnalysisPlaneHead::Keypoints)
      static_cast<void>(
          checked_prediction_extent(batch, plane.capacity_bytes, kMaximumPredictionTensorBytes));
    std::array<std::int64_t, runtime::kMaximumAnalysisRank + 1> shape{
      static_cast<std::int64_t>(batch)};
    std::copy_n(plane.shape.extents, plane.shape.rank, shape.begin() + 1);
    const at::IntArrayRef dimensions{shape.data(), std::size_t{1} + plane.shape.rank};
    if (!tensor.defined() || tensor.get_device() != device)
      tensor = torch::empty(dimensions, cuda.dtype(prediction_plane_scalar<Member>));
    else
      tensor.resize_(dimensions);
    for (std::size_t index = 0; index < batch; ++index) {
      auto& buffer = result.storage[index].[:Member:];
      buffer = plane;
      buffer.address = reinterpret_cast<std::uintptr_t>(tensor[index].data_ptr());
    }
  };
  visit_required_prediction_planes([&]<auto member> {
    prepare.template operator()<member>(result.planes[prediction_plane_slot<member>]);
  });
  if (limits.joints) {
    prepare.template operator()<^^Storage::keypoints>(result.keypoints);
    prepare.template operator()<^^Storage::keypoint_counts>(result.keypoint_counts);
  }
}

/// Owns reusable registered buffers and host views for completed prediction planes.
struct PredictionReadback final {
  /// Creates lane-local host storage while borrowing delivery index staging.
  explicit PredictionReadback(
      int device,
      const std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner>& retirement,
      mmltk::frameworks::gpu::PinnedHostBuffer::Operations operations,
      mmltk::backend::ml::cuda::NumaHostTensor& delivery_indices)
      : required([&]<std::size_t... I>(std::index_sequence<I...>) {
          return PredictionPlanes<torch_cuda::NumaHostTensor>{
            (static_cast<void>(I),
             torch_cuda::NumaHostTensor(device, {}, retirement, operations))...};
        }(std::make_index_sequence<kRequiredPredictionPlanes.size()>{})),
        masks(device, {}, retirement, operations),
        keypoints(device, {}, retirement, operations),
        indices(delivery_indices) {}

  /// Drops host views and releases settled buffers, permitting outstanding borrowers and reporting
  /// other registration errors.
  [[nodiscard]] CUresult Close() {
    values = {};
    mask_values = index_values = keypoint_values = torch::Tensor{};
    const auto release = [](auto& host) {
      const auto status = host.ReleaseSettled();
      return status == CUDA_ERROR_NOT_READY ? CUDA_SUCCESS : status;
    };
    for (auto& plane : required)
      if (const auto status = release(plane); status != CUDA_SUCCESS)
        return status;
    if (const auto status = release(masks); status != CUDA_SUCCESS)
      return status;
    if (const auto status = release(keypoints); status != CUDA_SUCCESS)
      return status;
    device_indices = selected_queries = packed_masks = torch::Tensor{};
    mask_workspace.ResetSettled();
    return CUDA_SUCCESS;
  }

  /// Queues the mandatory planes and any semantic joint packets for asynchronous host readback on
  /// the current CUDA stream.
  void Enqueue(AnnotationBatch& batch) {
    visit_required_prediction_planes([&]<auto member> {
      constexpr auto slot = prediction_plane_slot<member>;
      values[slot] =
          required[slot].view(batch.planes[slot].sizes(), prediction_plane_scalar<member>);
    });
    for (std::size_t slot = 0; slot < values.size(); ++slot)
      values[slot].copy_(batch.planes[slot], true);
    if (!batch.selections.empty() && batch.selections.front().keypoints) {
      const auto& first = *batch.selections.front().keypoints;
      const std::vector<int64_t> shape{static_cast<int64_t>(batch.selections.size()), first.size(1),
                                       first.size(2), first.size(3)};
      static_cast<void>(checked_prediction_extent(batch.selections.size() * first.size(1),
                                                  first.size(2) * sizeof(KeypointPrediction),
                                                  kMaximumPredictionTensorBytes));
      keypoint_values = keypoints.view(shape, at::kFloat);
      for (std::size_t index = 0; index < batch.selections.size(); ++index) {
        if (!batch.selections[index].keypoints)
          throw std::invalid_argument("prediction batch omitted keypoints");
        keypoint_values[index].copy_((*batch.selections[index].keypoints)[0], true);
      }
    } else
      keypoint_values = torch::Tensor{};
  }

  /// Synchronizes the current stream, settles the published counts and reserves host index space
  /// for filtering.
  void Read(AnnotationBatch& batch) {
    const auto stream = c10::cuda::getCurrentCUDAStream(batch.planes[kBoxes].get_device());
    const auto status = cudaStreamSynchronize(stream.stream());
    if (status != cudaSuccess)
      throw runtime::CudaOperationError{status, "prediction readback completion"};
    for (auto& annotation : batch.storage)
      annotation.count.SettleAfterCompletion(annotation.value_capacity);
    index_values = indices.view(batch.planes[kLabels].sizes(), at::kLong);
  }

  /// Registered host storage for required annotation planes.
  PredictionPlanes<torch_cuda::NumaHostTensor> required;
  /// Registered staging for selected mask values.
  torch_cuda::NumaHostTensor masks;
  /// Registered staging for joint packets.
  torch_cuda::NumaHostTensor keypoints;
  /// Borrowed host index allocation shared with ordered delivery.
  mmltk::backend::ml::cuda::NumaHostTensor& indices;
  /// Device-side selection indices used during compaction.
  torch::Tensor device_indices;
  /// Selected query ordinals used to address model results.
  torch::Tensor selected_queries;
  /// Bit-packed device mask bytes used when the readback plan selects packing.
  torch::Tensor packed_masks;
  /// Reusable scratch for selected mask processing.
  SelectedMaskWorkspace mask_workspace;
  /// Host tensor views of the required annotation planes.
  PredictionPlanes<torch::Tensor> values;
  /// Host view of selected masks.
  torch::Tensor mask_values;
  /// Host scratch filled with surviving detection indices during confidence filtering.
  torch::Tensor index_values;
  /// Host joint values used to construct semantic keypoint records.
  torch::Tensor keypoint_values;
};

/// Combines per-image requests with stream-wide defaults, pixel limits and optional head
/// availability before inference.
ResolvedPredictionDemand prediction_demand(const PredictRequest& options,
                                           const PredictionBackend& backend,
                                           const PredictionDelivery& delivery,
                                           const PredictionRecord& record, std::uint32_t width,
                                           std::uint32_t height) {
  const auto requested =
      delivery.demand ? delivery.demand(record.dataset_index) : PredictionDemand{};
  const bool bounded =
      width <= delivery.maximum_pixel_width && height <= delivery.maximum_pixel_height;
  const bool pixels =
      (delivery.source_pixels || requested.source_pixels || requested.native_pixels) &&
      static_cast<bool>(delivery.completed);
  const bool admitted = pixels && (requested.native_pixels || bounded);
  return {.pixels_requested = pixels,
          .pixels_admitted = admitted,
          .encoded_masks =
              ((delivery.encoded_masks && options.include_masks) || requested.encoded_masks) &&
              backend.has_masks(),
          .preview_masks = admitted &&
                           ((bounded && (delivery.source_pixels || requested.source_pixels) &&
                             options.include_masks) ||
                            requested.preview_masks) &&
                           backend.has_masks()};
}

/// Keeps the exact source and annotation tensors alive across asynchronous receiver work.
struct PredictionSourceStorage final {
  /// Original required planes contributing to the delivered result.
  PredictionPlanes<torch::Tensor> planes;
  /// Filtered planes exposed through annotation descriptors.
  PredictionPlanes<torch::Tensor> compact;
  /// Additional device tensors retained for optional products.
  std::array<torch::Tensor, 9U> products;
  /// Ownership of deferred masks from runtime execution.
  std::shared_ptr<void> backend_masks;
  /// Originating image or frame retained through delivery.
  std::shared_ptr<void> source;
};

/// Invokes the record receiver with requested pixels and retained annotation storage, omitting
/// unrequested data.
void deliver_prediction(const PredictionDelivery& delivery, const PredictionRecord& record,
                        PredictionPixels pixels, const AnnotationBatch& annotations,
                        std::size_t index, const PredictionReadback& readback,
                        std::shared_ptr<void> source) {
  if (!delivery.completed)
    return;
  if (!annotations.demand[index].pixels_requested)
    pixels = {};
  else if (!annotations.preview_failure.empty())
    pixels = {.preview_failure = annotations.preview_failure};
  else if (!annotations.demand[index].pixels_admitted)
    pixels = {.preview_failure = "Prediction preview exceeds the visual dimensions"};
  else if (pixels.chw || pixels.rgb8) {
    try {
      pixels.custody = std::make_shared<PredictionSourceStorage>(PredictionSourceStorage{
        annotations.planes,
        annotations.compact,
        {annotations.masks, readback.device_indices, readback.index_values,
         annotations.selections[index].query_indices,
         annotations.selections[index].mask_logits.value_or(torch::Tensor{}), annotations.keypoints,
         annotations.keypoint_counts, annotations.compact_keypoints,
         annotations.compact_keypoint_counts},
        annotations.runtime_selections[index].custody,
        std::move(source)});
    } catch (...) {
      pixels = {.preview_failure = "Prediction source custody allocation failed"};
    }
  }
  const runtime::AnalysisAnnotationStorage unavailable{
    .source_region = annotations.storage[index].source_region};
  const auto& current = pixels.chw || pixels.rgb8 ? annotations.storage[index] : unavailable;
  delivery.completed(record, std::move(pixels), current);
}

/// Filters readback candidates and builds semantic detections with requested masks and joint
/// information.
[[nodiscard]] std::vector<Prediction> copy_predictions(AnnotationBatch& batch, std::size_t index,
                                                       float threshold, PredictionReadback& storage,
                                                       int class_count) {
  const auto& demand = batch.demand[index];
  batch.preview_failure.clear();
  const auto count = batch.storage[index].count.value();
  if (count == 0)
    return {};
  const auto boxes = storage.values[kBoxes][index];
  const auto labels = storage.values[kLabels][index];
  const auto scores = storage.values[kScores][index];
  auto selected_indices =
      storage.index_values[index].narrow(0, 0, static_cast<std::int64_t>(count));
  auto* retained = selected_indices.data_ptr<std::int64_t>();
  std::vector<Prediction> result;
  const auto* box_values = boxes.data_ptr<float>();
  const auto* label_values = labels.data_ptr<std::int32_t>();
  const auto* score_values = scores.data_ptr<float>();
  std::size_t survivors = 0U;
  for (std::size_t detection = 0U; detection < count; ++detection) {
    if (label_values[detection] < 0 || label_values[detection] >= class_count)
      throw std::runtime_error("RF-DETR prediction class index is out of range");
    if (score_values[detection] < threshold) {
      continue;
    }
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
    if (!catalog)
      throw std::invalid_argument("keypoint predictions require a semantic catalog");
    for (std::size_t survivor = 0; survivor < survivors; ++survivor) {
      auto& prediction = result[survivor];
      const auto joints = catalog->keypoints(prediction.class_reference).names.size();
      if (joints > static_cast<std::size_t>(storage.keypoint_values.size(2)))
        throw std::invalid_argument("prediction keypoint extent differs from schema");
      const auto* source = storage.keypoint_values.data_ptr<float>() +
                           index * storage.keypoint_values.stride(0) +
                           retained[survivor] * storage.keypoint_values.stride(1);
      prediction.keypoints.reserve(joints);
      for (std::size_t joint = 0; joint < joints; ++joint) {
        const auto point =
            KeypointPredictionPacket::load(source + joint * KeypointPredictionPacket::size);
        prediction.keypoints.push_back(decode_prediction_keypoint(point));
      }
    }
  }
  auto& annotation = batch.storage[index];
  /// Runtime annotation type used to bind compact visual output.
  using Storage = runtime::AnalysisAnnotationStorage;
  const auto source_region = annotation.source_region;
  const runtime::AnalysisOutputCapacity compact_limits{static_cast<std::uint32_t>(result.size()),
                                                       annotation.keypoint_capacity,
                                                       source_region.width, source_region.height};
  const auto scalar_layout = annotation;
  annotation = {};
  annotation.source_region = source_region;
  annotation.class_domain = scalar_layout.class_domain;
  annotation.class_catalog = scalar_layout.class_catalog;
  if (result.empty() || (!demand.pixels_admitted && !demand.masks()))
    return result;
  const auto active = static_cast<std::int64_t>(result.size());
  selected_indices = selected_indices.narrow(0, 0, active);
  const auto& selection = batch.selections[index];
  const auto cuda = selection.query_indices.options();
  const auto stream = c10::cuda::getCurrentCUDAStream(batch.planes[kBoxes].get_device()).stream();
  PredictionRawPreparation preview(demand.pixels_admitted, annotation, batch.preview_failure,
                                   stream);
  const auto upload_survivors = [&] {
    if (!storage.device_indices.defined())
      storage.device_indices = torch::empty({active}, cuda);
    else
      storage.device_indices.resize_({active});
    storage.device_indices.copy_(selected_indices, true);
  };
  // Mask query selection is semantic work. BBox-only survivor upload belongs
  // entirely to optional preview preparation.
  if (demand.encoded_masks)
    upload_survivors();
  preview.Execute([&] {
    if (!demand.encoded_masks)
      upload_survivors();
    annotation = scalar_layout;
    annotation.masks = {};
    annotation.count.SetKnown(result.size(), annotation.value_capacity);
    // Reused compact buffers pair the callback metadata with precisely these survivors.
    const auto compact = [&]<std::meta::info Member>(torch::Tensor& destination,
                                                     const torch::Tensor& candidates) {
      if (!destination.defined())
        destination = torch::empty({0}, candidates.options());
      auto shape = candidates.sizes().vec();
      shape[0] = active;
      destination.resize_(shape);
      at::index_select_out(destination, candidates, 0, storage.device_indices);
      annotation.[:Member:] = runtime::analysis_plane_rule<Member>.describe(
                                compact_limits,
                                reinterpret_cast<std::uintptr_t>(destination.data_ptr()));
    };
    visit_required_prediction_planes([&]<auto member> {
      constexpr auto slot = prediction_plane_slot<member>;
      compact.template operator()<member>(batch.compact[slot], batch.planes[slot][index]);
    });
    if (scalar_layout.keypoints_available) {
      compact.template operator()<^^Storage::keypoints>(batch.compact_keypoints,
                                                        batch.keypoints[index]);
      compact.template operator()<^^Storage::keypoint_counts>(batch.compact_keypoint_counts,
                                                              batch.keypoint_counts[index]);
    }
    annotation.value_capacity = result.size();
  });
  if (!demand.encoded_masks && (!demand.preview_masks || !preview.available()))
    return result;
  const auto materialize_masks = [&] {
    const auto raw_mask_work = [&](auto&& work) {
      if (demand.encoded_masks)
        preview.Execute(std::forward<decltype(work)>(work));
      else
        std::forward<decltype(work)>(work)();
    };
    if (!selection.mask_logits)
      throw std::runtime_error("RF-DETR requested mask output is absent");
    if (!storage.selected_queries.defined())
      storage.selected_queries = torch::empty({0}, cuda);
    storage.selected_queries.resize_({1, active});
    at::index_select_out(storage.selected_queries, selection.query_indices, 1,
                         storage.device_indices);
    const auto width = source_region.width;
    const auto height = source_region.height;
    const auto pixels = checked_prediction_extent(width, height, kMaximumEncodedMaskPixels);
    const auto plan = PredictionMaskChunk::Resolve(result.size(), selection.mask_logits->size(2),
                                                   selection.mask_logits->size(3), height, width,
                                                   selection.mask_logits->element_size());
    const auto per_chunk = plan.count;
    const auto retained_capacity =
        storage.mask_workspace.RetainedCapacity(storage.masks.capacity_bytes());
    const auto packed_capacity =
        storage.packed_masks.defined() ? storage.packed_masks.storage().nbytes() : 0U;
    auto readback = PredictionMaskReadback::Resolve(plan, pixels, demand.encoded_masks,
                                                    retained_capacity, packed_capacity);
    if (!readback.FitsRetained(retained_capacity, packed_capacity, plan.retained_limit)) {
      // Host access has settled at the previous encoded chunk. Preview work and
      // scratch destruction stay ordered on the inference stream. Clear every
      // host alias before releasing the registered pages.
      storage.mask_values = torch::Tensor{};
      const auto released = storage.masks.ReleaseSettled();
      if (released != CUDA_SUCCESS)
        throw std::runtime_error("prediction mask scratch is still borrowed");
      storage.packed_masks = torch::Tensor{};
      storage.mask_workspace.ResetSettled();
      readback = PredictionMaskReadback::Resolve(plan, pixels, demand.encoded_masks, {}, 0U);
    }
    if (demand.preview_masks)
      raw_mask_work([&] {
        static_cast<void>(
            checked_prediction_extent(result.size(), pixels, kMaximumPredictionTensorBytes));
        if (!batch.masks.defined())
          batch.masks = torch::empty({active, height, width},
                                     batch.planes[kBoxes].options().dtype(torch::kUInt8));
        else
          batch.masks.resize_({active, height, width});
      });
    std::size_t remaining_runs = kMaximumPredictionMaskRuns;
    for (std::size_t start = 0; start < result.size(); start += per_chunk) {
      const auto chunk_size = std::min(per_chunk, result.size() - start);
      const auto chunk = static_cast<std::int64_t>(chunk_size);
      const auto masks = storage.mask_workspace.Materialize(
          *selection.mask_logits,
          storage.selected_queries.narrow(1, static_cast<std::int64_t>(start), chunk), height,
          width)[0];
      if (demand.preview_masks)
        raw_mask_work(
            [&] { batch.masks.narrow(0, static_cast<std::int64_t>(start), chunk).copy_(masks); });
      if (!demand.encoded_masks)
        continue;
      storage.mask_values = torch::Tensor{};
      if (readback.packed) {
        if (!storage.packed_masks.defined())
          storage.packed_masks = torch::empty({0}, masks.options().dtype(torch::kUInt8));
        storage.packed_masks.resize_(
            {1, chunk, static_cast<std::int64_t>(readback.bytes_per_mask)});
        pack_bool_masks_cuda_into(masks.unsqueeze(0), storage.packed_masks);
        storage.mask_values = storage.masks.view(storage.packed_masks.sizes(), torch::kUInt8);
        storage.mask_values.copy_(storage.packed_masks, true);
      } else {
        storage.mask_values = storage.masks.view(masks.sizes(), torch::kBool);
        storage.mask_values.copy_(masks, true);
      }
      const auto status = cudaStreamSynchronize(stream);
      if (status != cudaSuccess)
        throw runtime::CudaOperationError{status, "prediction mask chunk completion"};
      for (std::size_t offset = 0; offset < chunk_size; ++offset) {
        auto& prediction = result[start + offset];
        if (readback.packed) {
          encode_mask_from_packed_data_into(
              storage.mask_values.data_ptr<std::uint8_t>() + offset * readback.bytes_per_mask,
              height, width, prediction.mask, remaining_runs);
        } else {
          const auto* values = storage.mask_values.data_ptr<bool>();
          encode_mask_values_into(
              height, width, prediction.mask,
              [values, offset, pixels](std::uint32_t pixel) {
                return values[offset * pixels + pixel];
              },
              remaining_runs);
        }
        remaining_runs -= prediction.mask.runs.size();
        prediction.has_mask = true;
      }
    }
    annotation.masks_available = demand.preview_masks && preview.available();
    if (annotation.masks_available)
      annotation.masks = runtime::analysis_plane_rule<^^Storage::masks>.describe(
          compact_limits, reinterpret_cast<std::uintptr_t>(batch.masks.data_ptr()));
  };
  if (demand.encoded_masks)
    materialize_masks();
  else
    preview.Execute(materialize_masks);
  return result;
}

/// Owns an image decoded by stb and releases it with the matching decoder deallocator.
using DecodedPredictionImage = std::unique_ptr<stbi_uc, decltype(&stbi_image_free)>;

/// Builds detections and class domains, delivers any requested pixels and advances completed-image
/// progress.
void complete_prediction_record(PredictionRecord& record, std::size_t index,
                                const PredictRequest& options, const PredictionBackend& backend,
                                AnnotationBatch& annotations, PredictionReadback& readback,
                                const PredictionDelivery& delivery, PredictionRunResult& result,
                                std::size_t total, PredictionPixels pixels,
                                std::shared_ptr<void> source = {},
                                DecodedPredictionImage* decoded_source = nullptr) {
  record.detections =
      copy_predictions(annotations, index, options.threshold, readback,
                       static_cast<int>(backend.class_layout()->semantic()
                                            ? backend.class_layout()->catalog()->size()
                                            : backend.class_layout()->output_width()));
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
      } catch (...) {
        pixels = {.preview_failure = "Prediction decoded source custody allocation failed"};
      }
    }
    deliver_prediction(delivery, record, std::move(pixels), annotations, index, readback,
                       std::move(source));
  }
  ++result.processed_images;
  if (delivery.progress)
    delivery.progress(result.processed_images, total >= result.processed_images ? total : 0U);
}

/// Groups backend, preprocessing, readback and retained sources for one in-flight prediction batch.
struct PredictionLane final {
  /// Creates a lane with independent terminal retirement capacity.
  PredictionLane()
      : retirement(std::make_shared<mmltk::frameworks::gpu::TerminalCudaRetirementOwner>(16U)) {}

  /// Holds lane resources when CUDA cleanup cannot establish completion.
  std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner> retirement;
  /// Model execution instance bound to this lane's stream.
  std::unique_ptr<PredictionBackend> backend;
  /// Host transfer buffers and synchronization for this lane.
  std::unique_ptr<PredictionReadback> readback;
  /// Normalizes input batches and records the consumer stream for safe reuse.
  std::unique_ptr<GpuBatchPreprocessor> preprocessor;
  /// Output descriptors and selections belonging to this batch.
  AnnotationBatch annotations;
  /// Device-side input staging reused across batches.
  torch::Tensor staging;
  /// Host tensor view for arranging input before device transfer.
  torch::Tensor host;
  /// Registered storage backing the host input view.
  std::unique_ptr<mmltk::backend::ml::cuda::NumaHostTensor> host_staging;
  /// Reusable RGB resampler for image-file sources.
  std::unique_ptr<mmltk::backend::imaging::resample::RgbImageResizer> resizer;
  /// Host scratch for scaling decoded images to model geometry.
  std::unique_ptr<mmltk::backend::ml::cuda::NumaHostTensor> resize_workspace;
  /// Semantic result records in source order.
  std::vector<PredictionRecord> records;
  /// Per-record pixel descriptors and source timing information.
  std::vector<PredictionPixels> pixels;
  /// Decoded file images retained until optional visual delivery takes ownership.
  std::vector<DecodedPredictionImage> decoded;
  /// Shared device image copies protected against reuse while a receiver retains them.
  std::vector<std::shared_ptr<torch::Tensor>> retained_pixels;
  /// Source population used as the progress denominator.
  std::size_t total = 0;

  /// After the pool drains, closes the backend and releases readback and input buffers under the
  /// lane stream guard, returning the first failure.
  [[nodiscard]] runtime::RuntimeStatus Close(int device, runtime::BorrowedCommandStream stream) {
    c10::cuda::CUDAStreamGuard guard(
        c10::cuda::getStreamFromExternal(reinterpret_cast<cudaStream_t>(stream.native_handle),
                                         torch_cuda::checked_device_index(device)));
    if (!retirement->admission_open())
      return cudaErrorUnknown;
    annotations = {};
    if (backend) {
      if (const auto status = backend->Close(); status != runtime::kRuntimeSuccess)
        return status;
    }
    if (readback) {
      if (const auto status = readback->Close(); status != CUDA_SUCCESS)
        return static_cast<runtime::RuntimeStatus>(status);
    }
    host = torch::Tensor{};
    const auto release = [](const auto& memory) {
      return memory ? memory->ReleaseSettled() : CUDA_SUCCESS;
    };
    if (const auto status = release(host_staging); status != CUDA_SUCCESS)
      return static_cast<runtime::RuntimeStatus>(status);
    resizer.reset();
    if (const auto status = release(resize_workspace); status != CUDA_SUCCESS)
      return static_cast<runtime::RuntimeStatus>(status);
    return runtime::kRuntimeSuccess;
  }

  /// Resets per-batch source collections and initializes demand slots to backend capacity.
  void Begin() {
    records.clear();
    pixels.clear();
    decoded.clear();
    annotations.demand.assign(backend->batch_size(), {});
  }

  /// Associates a pixel descriptor with the latest record and resolves its delivery needs.
  void AddSource(const PredictRequest& options, const PredictionDelivery& delivery,
                 PredictionPixels source) {
    pixels.push_back(std::move(source));
    annotations.demand[pixels.size() - 1] = prediction_demand(
        options, *backend, delivery, records.back(), pixels.back().width, pixels.back().height);
  }

  /// Determines maximum source geometry and combined mask demand before binding per-image output
  /// regions.
  void Prepare(int device) {
    std::uint32_t width = 0, height = 0;
    bool masks = false, pixels_needed = false;
    for (std::size_t i = 0; i < pixels.size(); ++i) {
      const auto& demand = annotations.demand[i];
      width = std::max(width, pixels[i].width);
      height = std::max(height, pixels[i].height);
      masks = masks || demand.masks();
      pixels_needed = pixels_needed || demand.pixels_admitted;
    }
    prepare_annotations(annotations, backend->batch_size(),
                        backend->capacity(backend->batch_size(), width, height, masks), width,
                        height, device, masks, pixels_needed, backend->keypoint_capacity());
    for (std::size_t index = 0; index < pixels.size(); ++index)
      annotations.storage[index].source_region = {.width = pixels[index].width,
                                                  .height = pixels[index].height};
  }

  /// Returns reusable pixel storage, replacing a tensor still retained by another consumer.
  torch::Tensor& RetainPixels(std::size_t index, at::IntArrayRef shape,
                              const at::TensorOptions& options) {
    auto& retained = retained_pixels.at(index);
    if (!retained || retained.use_count() != 1)
      retained = std::make_shared<torch::Tensor>();
    if (!retained->defined())
      *retained = torch::empty(shape, options);
    else
      retained->resize_(shape);
    pixels[index].chw = retained->data_ptr<float>();
    return *retained;
  }

  /// Copies the source only when raw pixel delivery was admitted.
  void CopyPixels(std::size_t index, const torch::Tensor& source) {
    if (annotations.demand[index].pixels_admitted)
      RetainPixels(index, source.sizes(), source.options()).copy_(source);
  }

  /// Executes inference, clips compiled-image boxes to content bounds and queues readback when
  /// capacity exists.
  void Submit(const torch::Tensor& input, std::uintptr_t stream,
              const mmltk::backend::data::CompiledDataset* compiled = nullptr) {
    backend->Execute(input, annotations);
    if (compiled)
      for (std::size_t image = 0; image < records.size(); ++image) {
        const auto geometry =
            compiled->geometry(static_cast<std::uint32_t>(records[image].dataset_index));
        clip_prediction_boxes_(annotations.planes[kBoxes][image], geometry.offset_x,
                               geometry.offset_y, geometry.offset_x + geometry.resized_width,
                               geometry.offset_y + geometry.resized_height);
      }
    preprocessor->record_consumer(reinterpret_cast<cudaStream_t>(stream));
    if (annotations.storage.front().value_capacity)
      readback->Enqueue(annotations);
  }
};

/// Caps requested concurrency by the number of available batches when the population is known.
std::size_t inference_source_capacity(std::size_t requested, std::size_t population,
                                      std::size_t batch) {
  if (!population)
    return requested;
  return std::min(requested, 1 + (population - 1) / batch);
}
}  // namespace

/// Owns the reusable lane pool and records terminal failures across prediction runs.
struct PredictionSession::State final : std::enable_shared_from_this<PredictionSession::State> {
  /// Retirement authority protecting source readers and outstanding source work.
  std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner> source_retirement =
      std::make_shared<mmltk::frameworks::gpu::TerminalCudaRetirementOwner>(16U);
  /// Reserved terminal cleanup capacity for unsafe asynchronous resources.
  mmltk::frameworks::gpu::ReservedCudaRetirement retirement;
  /// Lease used to retain session state if ordinary cleanup cannot settle it.
  mmltk::frameworks::gpu::TerminalCudaRetirementLease source_lease;
  /// Schedules concurrent inference while supporting ordered delivery.
  std::unique_ptr<InferenceLanes> pool;
  /// Shared registered staging for selection indices consumed during delivery.
  std::unique_ptr<mmltk::backend::ml::cuda::NumaHostTensor> delivery_indices;
  /// Lane resources retained across compatible prediction requests.
  std::vector<std::shared_ptr<PredictionLane>> lanes;

  /// Configuration fields that must agree for execution state reuse.
  struct Binding {
    /// Requested model preset used when comparing lane configurations.
    std::string preset;
    /// Requested input edge in pixels, with zero allowing the artifact to supply it.
    std::uint32_t resolution;
    /// Per-image detection limit used to size postprocessing.
    std::size_t maximum_detections;
    /// Selected CUDA ordinal for compatible runs.
    int device;
    /// Borrowed command stream associated with this binding.
    runtime::BorrowedCommandStream stream;
    /// Numerical mode selected for native execution.
    ComputePrecision precision;
    /// NUMA location requested for host readback storage.
    int readback_node;
    /// Native model compilation policy.
    CompilationMode compilation_mode;
    /// Batch extent requested by the workflow.
    std::size_t requested_batch;
    /// Requires equality of all execution and storage binding fields.
    bool operator==(const Binding&) const = default;
  };

  /// Active reuse criteria when a lane pool has been initialized.
  std::optional<Binding> binding;
  /// CUDA ordinal needed to settle session resources.
  int device = -1;
  /// Borrowed command stream used for run submission and cleanup.
  runtime::BorrowedCommandStream command_stream{};
  /// Sticky unsafe retirement status recorded for this session.
  runtime::RuntimeStatus failure = runtime::kRuntimeSuccess;
  /// Independent failure from draining the source-reader guard.
  runtime::RuntimeStatus source_drain_failure = runtime::kRuntimeSuccess;
  /// Tracks adoption of caller-supplied retirement authority.
  bool authority_adopted = false;
  /// Host registration policy retained for reusable buffers.
  mmltk::frameworks::gpu::PinnedHostBuffer::Operations operations;
  /// Drains and releases prediction resources, preserving unsafe status on failure.
  [[nodiscard]] runtime::RuntimeStatus Close() noexcept;

  /// Returns the recorded failure or a status derived from closed retirement authorities and the
  /// supplied fallback.
  [[nodiscard]] runtime::RuntimeStatus UnsafeStatus(
      runtime::RuntimeStatus fallback = runtime::kRuntimeSuccess) const noexcept {
    if (failure != runtime::kRuntimeSuccess)
      return failure;
    const auto recorded = [&](const auto& owner) -> runtime::RuntimeStatus {
      if (owner.admission_open())
        return runtime::kRuntimeSuccess;
      if (fallback == runtime::kRuntimeSuccess)
        fallback = cudaErrorUnknown;
      return owner.fact().first_failure;
    };
    if (const auto status = recorded(*source_retirement); status != runtime::kRuntimeSuccess)
      return status;
    for (const auto& lane : lanes)
      if (const auto status = recorded(*lane->retirement); status != runtime::kRuntimeSuccess)
        return status;
    return fallback;
  }

  /// Throws a labeled CUDA error before proceeding when safe resource custody has been lost.
  void RequireSafeCustody(const char* operation) const {
    const auto status = UnsafeStatus();
    if (status != runtime::kRuntimeSuccess)
      throw runtime::CudaOperationError{status, operation};
  }

  /// Records a terminal status and transfers the session into reserved custody when a lease is
  /// available.
  [[nodiscard]] runtime::RuntimeStatus Fail(
      runtime::RuntimeStatus status = cudaErrorUnknown) noexcept {
    failure = UnsafeStatus(status == runtime::kRuntimeSuccess ? cudaErrorUnknown : status);
    if (source_lease)
      std::move(source_lease)
          .Install(mmltk::frameworks::gpu::TerminalCudaCustody::Share(shared_from_this()),
                   static_cast<cudaError_t>(failure));
    return failure;
  }

  /// Preserves distinct drain and retirement failures while cleaning up after a prediction error.
  void CloseAfterFailure(const runtime::CudaOperationError* cause = nullptr) {
    // A guard drain is a distinct operation even if its status equals the source failure.
    if (source_drain_failure != runtime::kRuntimeSuccess)
      throw runtime::CudaOperationError{source_drain_failure, "prediction exceptional retirement"};
    // Close may report the originating source failure again, or discover a separate failed settlement.
    const auto recorded = cause ? UnsafeStatus() : runtime::kRuntimeSuccess;
    auto status = Close();
    if (status == runtime::kRuntimeSuccess) {
      if (!cause)
        return;
      status = Fail(cause->status());
      if (status == cause->status())
        return;
    } else if (cause && status == recorded && status == cause->status())
      return;
    throw runtime::CudaOperationError{status, "prediction exceptional retirement"};
  }

  /// Verifies compatibility or reconfigures the pool for a selected artifact and execution policy.
  void Bind(const PredictRequest& options, ResolvedInferenceArtifact selected,
            runtime::BorrowedCommandStream stream, std::stop_token stop, int node,
            std::size_t population) {
    selected.selection.BindSuppliedSelection(
        selected.path, options.class_layout_path, stop,
        "prediction admission does not match selected artifact");
    Binding requested{options.preset_name,
                      options.resolution > 0 ? static_cast<std::uint32_t>(options.resolution) : 0U,
                      options.max_dets_per_image,
                      options.device_id,
                      stream,
                      options.precision,
                      node,
                      options.compilation_mode,
                      options.batch_size};
    if (binding == requested && !lanes.empty() && lanes.front()->backend &&
        lanes.size() == inference_source_capacity(static_cast<std::size_t>(options.lanes),
                                                  population,
                                                  lanes.front()->backend->batch_size()) &&
        lanes.front()->backend->Matches(selected, options.class_layout_path, stop))
      return;
    const auto status = Close();
    if (status != runtime::kRuntimeSuccess)
      throw runtime::CudaOperationError{status, "RF-DETR inference pool rebind"};
    device = requested.device;
    command_stream = requested.stream;
    pool = std::make_unique<InferenceLanes>(
        device, inference_source_capacity(static_cast<std::size_t>(options.lanes), population, 1));
    delivery_indices = std::make_unique<mmltk::backend::ml::cuda::NumaHostTensor>(
        device, std::shared_ptr<void>{}, source_retirement, operations);
    lanes.reserve(pool->capacity());
    for (std::size_t index = 0; index < pool->capacity(); ++index) {
      lanes.push_back(std::make_shared<PredictionLane>());
      auto& lane = *lanes.back();
      c10::cuda::CUDAStreamGuard guard(c10::cuda::getStreamFromExternal(
          reinterpret_cast<cudaStream_t>(pool->stream(index).native_handle),
          torch_cuda::checked_device_index(device)));
      lane.backend = index == 0
                         ? std::make_unique<PredictionBackend>(
                               options, selected, pool->stream(index), lane.retirement, operations)
                         : std::make_unique<PredictionBackend>(
                               *lanes.front()->backend, pool->stream(index), lane.retirement);
      if (index == 0)
        lane.backend->Initialize(options, stop);
      else
        lane.backend->Clone(*lanes.front()->backend, stop);
      if (index == 0) {
        if (selected.kind == InferenceArtifactKind::Weights)
          lane.backend->RequireSourcesUnchanged(stop);
        pool->RestrictCapacity(inference_source_capacity(static_cast<std::size_t>(options.lanes),
                                                         population, lane.backend->batch_size()));
        // All lane weight reads follow the completed initial load/freeze.
        pool->ReleaseSource(0);
      }
      const auto batch = lane.backend->batch_size();
      lane.readback = std::make_unique<PredictionReadback>(device, lane.retirement, operations,
                                                           *delivery_indices);
      lane.preprocessor = std::make_unique<GpuBatchPreprocessor>(
          static_cast<std::int64_t>(batch), lane.backend->resolution(), lane.backend->resolution(),
          device, lane.backend->input_type());
      lane.retained_pixels.resize(batch);
    }
    lanes.front()->backend->RequireSourcesUnchanged(stop);
    binding.emplace(std::move(requested));
  }

  /// Finishes and delivers the oldest outstanding batch to preserve source ordering.
  void DeliverOldest(const PredictRequest& options, const PredictionDelivery& delivery,
                     PredictionRunResult& result) {
    const auto index = pool->WaitOldest();
    auto& lane = *lanes[index];
    c10::cuda::CUDAStreamGuard guard(c10::cuda::getStreamFromExternal(
        reinterpret_cast<cudaStream_t>(pool->stream(index).native_handle),
        torch_cuda::checked_device_index(device)));
    lane.backend->Settle();
    if (lane.annotations.storage.front().value_capacity)
      lane.readback->Read(lane.annotations);
    for (std::size_t image = 0; image < lane.records.size(); ++image)
      complete_prediction_record(lane.records[image], image, options, *lane.backend,
                                 lane.annotations, *lane.readback, delivery, result, lane.total,
                                 lane.pixels[image], lane.retained_pixels[image],
                                 lane.decoded.empty() ? nullptr : &lane.decoded[image]);
    pool->ReleaseOldest();
  }

  /// Runs the resolved backend over the selected dataset, images or video with caller delivery and
  /// cancellation controls.
  [[nodiscard]] PredictionRunResult RunResolved(
      const PredictRequest&, const ResolvedInferenceArtifact&, runtime::BorrowedCommandStream,
      const PredictionDelivery&, std::shared_ptr<const mmltk::backend::data::CompiledDataset>,
      std::size_t);
};

PredictionSession::PredictionSession() : state_(std::make_shared<State>()) {
}

PredictionSession::~PredictionSession() {
  auto status = Close();
  if (status == runtime::kRuntimeSuccess)
    status = state_->UnsafeStatus();
  if (status != runtime::kRuntimeSuccess) {
    auto state = std::move(state_);
    auto lease = std::move(state->retirement.lease);
    std::move(lease).Install(mmltk::frameworks::gpu::TerminalCudaCustody::Share(std::move(state)),
                             static_cast<cudaError_t>(status));
  }
}

bool PredictionSession::HasUnsafeCustody() const noexcept {
  return state_->UnsafeStatus() != runtime::kRuntimeSuccess;
}

mmltk::backend::ml::runtime::RuntimeStatus PredictionSession::Close() noexcept {
  return state_->Close();
}

runtime::RuntimeStatus PredictionSession::State::Close() noexcept {
  binding.reset();
  if (failure != runtime::kRuntimeSuccess || !source_retirement->admission_open())
    return UnsafeStatus();
  if (!pool && lanes.empty() && !delivery_indices)
    return runtime::kRuntimeSuccess;
  // This synchronous boundary retains State until Run has finalized the scope.
  // Select the available driver status before transferring terminal custody.
  mmltk::frameworks::gpu::CudaContextScope context({nullptr, nullptr});
  const auto fail = [&](runtime::RuntimeStatus status = cudaErrorUnknown) noexcept {
    return Fail(context.status() == CUDA_SUCCESS
                    ? status
                    : static_cast<runtime::RuntimeStatus>(context.status()));
  };
  try {
    return context.Run([&]() -> runtime::RuntimeStatus {
      if (pool) {
        const auto status = pool->Drain();
        if (status != runtime::kRuntimeSuccess)
          return Fail(status);
      }
      for (std::size_t index = 0; index < lanes.size(); ++index) {
        if (const auto status = lanes[index]->Close(device, pool->stream(index));
            status != runtime::kRuntimeSuccess)
          return Fail(status);
      }
      if (const auto status = UnsafeStatus(); status != runtime::kRuntimeSuccess)
        return Fail(status);
      lanes.clear();
      if (delivery_indices) {
        const auto status = delivery_indices->ReleaseSettled();
        if (status != CUDA_SUCCESS && status != CUDA_ERROR_NOT_READY)
          return Fail(static_cast<runtime::RuntimeStatus>(status));
        delivery_indices.reset();
      }
      if (pool) {
        const auto status = pool->Close();
        if (status != runtime::kRuntimeSuccess)
          return Fail(status);
        pool.reset();
      }
      if (!source_retirement->admission_open())
        return Fail();
      return runtime::kRuntimeSuccess;
    });
  } catch (const runtime::CudaOperationError& error) {
    return fail(error.status());
  } catch (const mmltk::frameworks::gpu::CudaError& error) {
    return fail(error.status());
  } catch (...) {
    return fail();
  }
}

PredictRequest finalize_predict_request(PredictRequest request) {
  validate_predict_request(request);
  const bool compiled = request.source_kind == PredictSourceKind::CompiledDataset;
  if (compiled) {
    request.compiled_path = std::filesystem::absolute(request.compiled_path);
  }
  return request;
}

PredictionRunResult run_prediction(const PredictRequest& request) {
  PredictionSession session;
  const auto stream = torch_cuda::current_torch_cuda_stream(request.device_id);
  return session.RunAndWrite(request, {.native_handle = stream, .valid = true});
}

PredictionRunResult PredictionSession::Run(const PredictRequest& request,
                                           const runtime::BorrowedCommandStream command_stream,
                                           const PredictionDelivery& delivery) {
  const auto options = finalize_predict_request(request);
  const auto selected =
      resolve_inference_artifact(options, options.backend, options.deployment, delivery.selection);
  return RunResolved(options, selected, command_stream, delivery);
}

PredictionRunResult PredictionSession::RunResolved(
    const PredictRequest& request, const ResolvedInferenceArtifact& artifact,
    const runtime::BorrowedCommandStream command_stream, const PredictionDelivery& delivery,
    std::shared_ptr<const mmltk::backend::data::CompiledDataset> source,
    std::size_t prefetch_factor) {
  if (!command_stream)
    throw std::invalid_argument("RF-DETR prediction command stream is invalid");
  auto options = request;
  if (source) {
    source->require_matching_path(options.compiled_path);
    options.compiled_path = source->path();
  }
  options = finalize_predict_request(std::move(options));
  state_->RequireSafeCustody("prediction session has unobservable CUDA custody");
  PredictionRunResult result;
  if (delivery.stop.stop_requested()) {
    result.cancelled = true;
    return result;
  }
  if (delivery.retirement && delivery.retirement != state_->source_retirement) {
    if (state_->authority_adopted)
      throw std::invalid_argument("prediction session retirement authority cannot change");
    state_->source_retirement = delivery.retirement;
  }
  state_->authority_adopted = true;
  state_->RequireSafeCustody("prediction delivery custody is unproved");
  try {
    if (!state_->source_lease)
      state_->source_lease =
          mmltk::frameworks::gpu::ReserveTerminalCudaLease(*state_->source_retirement);
    if (state_->lanes.empty())
      state_->operations = delivery.registered_host_operations;
    torch_cuda::run_on_torch_cuda_stream(options.device_id, command_stream.native_handle, [&] {
      result = state_->RunResolved(options, artifact, command_stream, delivery, std::move(source),
                                   prefetch_factor);
    });
  } catch (const runtime::CudaOperationError& error) {
    state_->CloseAfterFailure(&error);
    throw;
  } catch (const ArtifactPublicationCancelled&) {
    state_->CloseAfterFailure();
    result.cancelled = true;
  } catch (const mmltk::frameworks::gpu::CudaContextFailure& error) {
    state_->CloseAfterFailure();
    if (error.terminal()) {
      const auto status = state_->Fail(cudaErrorUnknown);
      throw runtime::CudaOperationError{status, "prediction video caller context"};
    }
    throw;
  } catch (...) {
    state_->CloseAfterFailure();
    throw;
  }
  state_->RequireSafeCustody("prediction source teardown");
  return result;
}

PredictionRunResult PredictionSession::RunAndWrite(
    const PredictRequest& request, const runtime::BorrowedCommandStream command_stream,
    const PredictionDelivery& delivery) {
  PredictionJsonWriter writer(request);
  auto combined = delivery;
  combined.encoded_masks = true;
  combined.begin = [&](const auto& summary) {
    writer.Begin(summary);
    if (delivery.begin)
      delivery.begin(summary);
  };
  combined.completed = [&](const auto& record, auto pixels, const auto& annotations) {
    writer.Append(record);
    if (delivery.completed)
      delivery.completed(record, pixels, annotations);
  };
  auto result = Run(request, command_stream, combined);
  // This is the operation's completion claim: later Stop cannot invalidate
  // a successfully committed file. Any close/rename error still fails the run.
  result.cancelled = result.cancelled || delivery.stop.stop_requested();
  if (!result.cancelled)
    writer.Complete();
  return result;
}

PredictionRunResult PredictionSession::State::RunResolved(
    const PredictRequest& options, const ResolvedInferenceArtifact& selected_artifact,
    runtime::BorrowedCommandStream execution_stream, const PredictionDelivery& delivery,
    std::shared_ptr<const mmltk::backend::data::CompiledDataset> compiled,
    const std::size_t prefetch_factor) {
  const auto execution = mmltk::frameworks::gpu::resolve_device_execution(
      options.device_id, mmltk::common::system::NumaTopology::Capture(), options.numa_node,
      options.cpu_affinity);
  const auto& placement = execution.placement;
  mmltk::common::system::ScopedExecutionPolicy policy(
      mmltk::common::system::ExecutionPolicyRequest::compute_group(placement, "predict"));
  std::shared_ptr<mmltk::backend::media::video::VideoFileSource> video;
  std::size_t population = 0;
  if (options.source_kind == PredictSourceKind::CompiledDataset) {
    if (!compiled)
      compiled = inference_detail::open_source(options.compiled_path);
    population = compiled->header().num_images;
  } else if (options.source_kind == PredictSourceKind::ImageFiles)
    population = options.image_inputs.size();
  const auto total =
      options.limit_images && population ? std::min(options.limit_images, population) : population;
  Bind(options, selected_artifact, execution_stream, delivery.stop, placement.numa_node,
       total ? total : options.limit_images);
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
  result.source_images = compiled ? population : 0;
  result.execution = derive_execution_facts(options, 0);
  result.execution.admitted_capacity = pool->capacity();
  result.execution.effective_batch_per_model = result.execution.aggregate_round_images =
      checked_training_product(batch_size, pool->capacity());
  if (pool->capacity() < static_cast<std::size_t>(options.lanes))
    result.execution.limitation = ExecutionLimitation::SourceCapacity;
  const auto cancelled = [&] {
    result.cancelled = true;
    finish_prediction_run(result, started);
    return std::move(result);
  };
  if (options.source_kind == PredictSourceKind::VideoFile) {
    const auto bytes = checked_prediction_extent(3U, sizeof(float), kMaximumPredictionTensorBytes);
    video = std::make_shared<mmltk::backend::media::video::VideoFileSource>(
        options.video_path,
        mmltk::backend::media::video::VideoFrameCapacity{kMaximumPredictionTensorBytes / bytes},
        options.device_id, execution_stream.native_handle, delivery.stop, source_retirement);
    if (delivery.stop.stop_requested())
      return cancelled();
    // Container frame counts are advisory, so they never restrict forward capacity.
    if (delivery.media_begin) {
      const auto info = video->media_info();
      if (!info || delivery.stop.stop_requested())
        return cancelled();
      delivery.media_begin(*info);
    }
    if (delivery.stop.stop_requested())
      return cancelled();
    video->SetAudioConsumer(delivery.audio);
  }
  std::shared_ptr<mmltk::backend::data::DatasetLoader> loader;
  if (compiled) {
    if (compiled->header().image_width != backend.resolution() ||
        compiled->header().image_height != backend.resolution())
      throw std::invalid_argument("compiled dataset resolution does not match RF-DETR artifact");
    if (delivery.stop.stop_requested())
      return cancelled();
    try {
      loader = inference_detail::make_loader(compiled, options, batch_size, prefetch_factor,
                                             execution, source_retirement, delivery.stop);
    } catch (const mmltk::backend::data::ReadCancelled&) {
      if (!delivery.stop.stop_requested())
        throw;
      return cancelled();
    }
  }

  /// Guards source lifetimes through lane drain, including failures between asynchronous reads and
  /// completion recording.
  struct SourceReaders final {
    /// Session receiving any exceptional drain failure.
    State& state;
    /// Dataset workers and source storage retained during compiled reads.
    std::shared_ptr<mmltk::backend::data::DatasetLoader> loader;
    /// Video source retained through pending frame consumption.
    std::shared_ptr<mmltk::backend::media::video::VideoFileSource> video;
    /// Reserved terminal ownership for a source that cannot be drained.
    mmltk::frameworks::gpu::TerminalCudaRetirementLease lease;
    /// Records successful drain to prevent duplicate settlement.
    bool settled = false;

    /// Drains the lane pool unless it has already settled successfully.
    [[nodiscard]] runtime::RuntimeStatus Drain() noexcept {
      if (settled)
        return runtime::kRuntimeSuccess;
      const auto status = state.pool->Drain();
      settled = status == runtime::kRuntimeSuccess;
      return status;
    }

    /// Stops loader workers and retains the source in terminal custody if the final drain fails.
    ~SourceReaders() noexcept {
      const auto status = Drain();
      if (status == runtime::kRuntimeSuccess)
        return;
      state.source_drain_failure = status;
      // This guard runs before the source local is destroyed, including failure
      // between an asynchronous raw-frame read and its source completion event.
      if (loader) {
        try {
          loader->stop_workers();
        } catch (...) {
        }
      }
      std::shared_ptr<void> source = loader ? std::static_pointer_cast<void>(std::move(loader))
                                            : std::static_pointer_cast<void>(std::move(video));
      if (source)
        std::move(lease).Install(
            mmltk::frameworks::gpu::TerminalCudaCustody::Share(std::move(source)),
            static_cast<cudaError_t>(status));
      static_cast<void>(state.Fail(status));
    }
  } source_readers{*this, loader, video,
                   mmltk::frameworks::gpu::ReserveTerminalCudaLease(*source_retirement)};

  if (delivery.admitted)
    delivery.admitted(result.execution);
  if (delivery.begin)
    delivery.begin(result);
  if (loader && !delivery.stop.stop_requested()) {
    started = std::chrono::steady_clock::now();
    try {
      loader->begin_epoch();
    } catch (const mmltk::backend::data::ReadCancelled&) {
      if (!delivery.stop.stop_requested())
        throw;
    }
  }
  std::size_t admitted = 0;
  bool ended = false;
  const auto cuda =
      torch::TensorOptions().dtype(at::kFloat).device(torch::kCUDA, options.device_id);
  while (!ended && !delivery.stop.stop_requested() && (!total || admitted < total) &&
         (!options.limit_images || admitted < options.limit_images)) {
    if (pool->pending() == pool->capacity())
      DeliverOldest(options, delivery, result);
    if (delivery.stop.stop_requested())
      break;
    const auto index = pool->Admit();
    auto& lane = *lanes[index];
    lane.Begin();
    lane.total = total;
    const auto stream = pool->stream(index);
    c10::cuda::CUDAStreamGuard stream_guard(
        c10::cuda::getStreamFromExternal(reinterpret_cast<cudaStream_t>(stream.native_handle),
                                         torch_cuda::checked_device_index(device)));
    torch::Tensor input;
    if (loader) {
      const auto& header = compiled->header();
      DatasetBatchLease lease(loader, source_retirement);
      mmltk::backend::data::Batch batch{};
      try {
        if (!loader->next_batch(batch, delivery.stop)) {
          ended = true;
          break;
        }
      } catch (const mmltk::backend::data::ReadCancelled&) {
        if (!delivery.stop.stop_requested())
          throw;
        break;
      }
      lease.Adopt(batch);
      lease.Handoff(stream.native_handle);
      if (delivery.stop.stop_requested()) {
        lease.Release();
        break;
      }
      for (std::size_t image = 0; image < batch.num_images; ++image) {
        const auto dataset_index = batch.image_indices[image];
        lane.records.push_back({.dataset_index = dataset_index,
                                .image_id = compiled_image_id(dataset_index),
                                .source_name = std::to_string(dataset_index)});
        const auto geometry = compiled->geometry(dataset_index);
        const auto& original_image = compiled->image_entry(dataset_index);
        const auto sx = static_cast<double>(original_image.original_width) / geometry.resized_width;
        const auto sy =
            static_cast<double>(original_image.original_height) / geometry.resized_height;
        lane.records.back().original_transform = {sx, sy,
                                                  -static_cast<double>(geometry.offset_x) * sx,
                                                  -static_cast<double>(geometry.offset_y) * sy};
        lane.AddSource(options, delivery,
                       {.width = header.image_width,
                        .height = header.image_height,
                        .device = device,
                        .stream = stream.native_handle});
        if (!batch.ranges && lane.annotations.demand[image].pixels_admitted) {
          auto pixels = torch::from_blob(
              const_cast<float*>(batch.device_images + image * header.image_stride / sizeof(float)),
              {3, header.image_height, header.image_width}, cuda);
          lane.CopyPixels(image, pixels);
        }
      }
      try {
        input = lane.preprocessor->run(
            batch, static_cast<std::int64_t>(batch_size),
            [&](std::size_t image) -> std::span<float> {
              if (!lane.annotations.demand[image].pixels_admitted)
                return {};
              auto& retained =
                  lane.RetainPixels(image, {3, header.image_height, header.image_width}, cuda);
              return {retained.data_ptr<float>(), header.image_stride / sizeof(float)};
            });
      } catch (const mmltk::backend::data::ReadCancelled&) {
        if (!delivery.stop.stop_requested())
          throw;
        lease.Release();
        break;
      }
      // The loader records completion after the lane's pixel copies and normalization.
      // Its consumer worker returns the physical slot when those reads settle.
      lease.Release();
    } else {
      const auto input_resolution = static_cast<int>(backend.resolution());
      if (!lane.staging.defined())
        lane.staging = torch::empty(
            {static_cast<std::int64_t>(batch_size), 3, input_resolution, input_resolution}, cuda);
      for (std::size_t image = 0; image < batch_size && !delivery.stop.stop_requested(); ++image) {
        const auto source_index = admitted + image;
        if ((total && source_index >= total) ||
            (options.limit_images && source_index >= options.limit_images))
          break;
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
          lane.total = options.limit_images && known
                           ? std::min<std::size_t>(known, options.limit_images)
                           : known;
          if (delivery.decoded)
            delivery.decoded(frame->index + 1, lane.total >= frame->index + 1 ? lane.total : 0);
          if (delivery.before_frame &&
              !delivery.before_frame(frame->presentation_seconds, video->frames_per_second())) {
            ended = true;
            break;
          }
          lane.records.push_back({.dataset_index = static_cast<std::int64_t>(frame->index),
                                  .image_id = static_cast<std::int64_t>(frame->index + 1),
                                  .source_name = options.video_path.string()});
          lane.AddSource(options, delivery,
                         {.width = frame->width,
                          .height = frame->height,
                          .device = device,
                          .stream = stream.native_handle,
                          .timing = frame->timing});
          pool->WaitSource(index, execution_stream);
          const auto source = torch::from_blob(const_cast<float*>(frame->chw),
                                               {1, 3, frame->height, frame->width}, cuda);
          auto resized = lane.staging.narrow(0, image, 1);
          at::upsample_bilinear2d_out(resized, source, {input_resolution, input_resolution}, false);
          lane.CopyPixels(image, source[0]);
          pool->ReleaseSource(index, execution_stream);
        } else {
          if (!lane.host.defined()) {
            lane.host_staging = std::make_unique<mmltk::backend::ml::cuda::NumaHostTensor>(
                device, std::shared_ptr<void>{}, lane.retirement, operations);
            lane.host = lane.host_staging->view(
                {static_cast<std::int64_t>(batch_size), 3, input_resolution, input_resolution},
                at::kFloat);
          }
          if (!lane.resizer) {
            lane.resizer = std::make_unique<mmltk::backend::imaging::resample::RgbImageResizer>(1);
            lane.resize_workspace = std::make_unique<mmltk::backend::ml::cuda::NumaHostTensor>(
                device, std::shared_ptr<void>{}, lane.retirement, operations);
          }
          const auto& source = options.image_inputs[source_index];
          int width = 0, height = 0, channels = 0;
          lane.decoded.emplace_back(
              stbi_load(source.image_path.c_str(), &width, &height, &channels, 3),
              &stbi_image_free);
          auto* pixels = lane.decoded.back().get();
          if (!pixels || width <= 0 || height <= 0)
            throw std::runtime_error("failed to decode RF-DETR prediction image: " +
                                     source.image_path.string());
          lane.records.push_back(
              {.dataset_index = static_cast<std::int64_t>(source_index),
               .image_id =
                   source.image_id ? source.image_id : static_cast<std::int64_t>(source_index + 1),
               .source_name =
                   source.source_name.empty() ? source.image_path.string() : source.source_name});
          lane.AddSource(options, delivery,
                         {.width = static_cast<std::uint32_t>(width),
                          .height = static_cast<std::uint32_t>(height),
                          .device = device,
                          .stream = stream.native_handle});
          /// Image resampling formats and resize modes used for decoded file inputs.
          using namespace mmltk::backend::imaging::resample;
          const auto plan = RgbImageResizer::workspace_plan(
              width, height, input_resolution, input_resolution, ImageResizeMode::Stretch, false,
              RgbPixelFormat::RGB8, nullptr, options.resize_method);
          // Each lane retains its registered high-water scratch. CPU tensor views
          // and opaque Torch temporaries retire synchronously before the next image;
          // the separate host batch stays pinned until its H2D reader settles.
          auto scratch = plan.bytes()
                             ? lane.resize_workspace->view(
                                   {mmltk::common::math::checked_cast<std::int64_t>(
                                       plan.bytes(), "prediction resize storage overflow")},
                                   at::kByte)
                             : torch::Tensor{};
          lane.resizer->prepare(
              plan, plan.bytes()
                        ? std::span(reinterpret_cast<std::byte*>(scratch.data_ptr<std::uint8_t>()),
                                    plan.bytes())
                        : std::span<std::byte>{});
          const auto target_row = static_cast<std::size_t>(input_resolution) * sizeof(float);
          const auto target_plane = target_row * input_resolution;
          lane.resizer->resize_to_planar(
              {pixels,
               {static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height),
                std::size_t(width) * 3, 0, std::size_t(width) * height * 3, RgbPixelFormat::RGB8}},
              {lane.host[image].data_ptr<float>(),
               {static_cast<std::uint32_t>(input_resolution),
                static_cast<std::uint32_t>(input_resolution), target_row, target_plane,
                target_plane * 3, RgbPixelFormat::PlanarUnitSrgbF32}},
              ImageResizeMode::Stretch);
        }
      }
      if (lane.records.empty()) {
        ended = true;
        break;
      }
      if (!video)
        lane.staging.narrow(0, 0, lane.records.size())
            .copy_(lane.host.narrow(0, 0, lane.records.size()), true);
      input = lane.preprocessor->run(
          {.num_images = lane.records.size(), .device_images = lane.staging.data_ptr<float>()},
          static_cast<std::int64_t>(batch_size));
      pool->ReleaseSource(index);
    }
    lane.Prepare(device);
    lane.Submit(input, stream.native_handle, compiled.get());
    pool->Submitted(index);
    admitted += lane.records.size();
  }
  // An EOF/Stop may leave a reserved, unsubmitted final slot. It has no output;
  // settle only the ordered submitted prefix, then retire the partial source work.
  while (pool->pending() && result.processed_images < admitted)
    DeliverOldest(options, delivery, result);
  if (const auto status = source_readers.Drain(); status != runtime::kRuntimeSuccess)
    throw runtime::CudaOperationError{status, "drain inference pool"};
  result.cancelled = delivery.stop.stop_requested();
  finish_prediction_run(result, started);
  return result;
}

/// Tracks one streamed prediction document until final output installation.
struct PredictionJsonWriter::State final {
  /// Prediction settings controlling output location and metadata.
  PredictRequest request;
  /// Staged output path removed if the writer does not commit.
  std::filesystem::path temporary;
  /// File stream receiving the incremental JSON document.
  std::ofstream stream;
  /// Admitted catalog used to encode class references.
  std::shared_ptr<const mmltk::backend::data::catalog::ClassCatalog> class_catalog;
  /// Suppresses the leading record separator.
  bool first = true;
  /// Indicates the document header and result collection have started.
  bool begun = false;
  /// Marks successful installation so cleanup leaves the published document intact.
  bool committed = false;
};

PredictionJsonWriter::PredictionJsonWriter(const PredictRequest& request)
    : state_(std::make_unique<State>()) {
  if (request.output_path.empty())
    throw std::invalid_argument("prediction JSON requires an output path");
  state_->request = request;
}

PredictionJsonWriter::~PredictionJsonWriter() {
  try {
    if (state_->stream.is_open())
      state_->stream.close();
  } catch (...) {
  }
  if (!state_->temporary.empty() && !state_->committed) {
    std::error_code error;
    std::filesystem::remove(state_->temporary, error);
  }
}

void PredictionJsonWriter::Begin(const PredictionRunResult& result) {
  if (state_->request.output_path.empty())
    return;
  if (state_->begun)
    throw std::logic_error("prediction JSON was already started");
  static std::atomic<std::uint64_t> sequence{0U};
  state_->temporary = state_->request.output_path.string() + ".tmp." + std::to_string(::getpid()) +
                      "." + std::to_string(++sequence);
  state_->stream.exceptions(std::ios::badbit | std::ios::failbit);
  state_->stream.open(state_->temporary);
  state_->class_catalog = result.class_catalog;
  nlohmann::json output = {
    {"source_kind", predict_source_kind_name(state_->request.source_kind)},
    {"model_kind", result.artifacts.input_kind},
    {"model_path", result.artifacts.input_path.string()},
    {"preset_name", result.artifacts.config.preset_name},
    {"backend", result.backend_name},
    {"mask_rle_encoding", imaging::kMaskRleEncoding},
    {"class_domain",
     result.class_domain == mmltk::backend::data::catalog::ClassReferenceDomain::Foreground
         ? "foreground"
         : "raw_output_slot"},
    {"class_layout", nlohmann::json::parse(encode_class_layout(result.artifacts.class_layout))},
  };
  if (state_->request.source_kind == PredictSourceKind::CompiledDataset) {
    output["compiled_path"] = state_->request.compiled_path.string();
  } else if (state_->request.source_kind == PredictSourceKind::VideoFile) {
    output["video_path"] = state_->request.video_path.string();
  } else {
    output["input_image_count"] = state_->request.image_inputs.size();
  }
  if (!result.artifacts.weights_path.empty()) {
    output["weights_path"] = result.artifacts.weights_path.string();
  }
  if (!result.artifacts.onnx_path.empty()) {
    output["onnx_path"] = result.artifacts.onnx_path.string();
  }
  if (!result.artifacts.tensorrt_path.empty()) {
    output["tensorrt_path"] = result.artifacts.tensorrt_path.string();
  }
  auto prefix = output.dump();
  prefix.pop_back();
  state_->stream << prefix << ",\"records\":[";
  state_->begun = true;
}

void PredictionJsonWriter::Append(const PredictionRecord& record) {
  if (state_->request.output_path.empty())
    return;
  if (!state_->begun || state_->committed)
    throw std::logic_error("prediction JSON is not writable");
  if (!state_->first)
    state_->stream << ',';
  state_->stream << prediction_record_json(record, state_->class_catalog.get()).dump();
  state_->first = false;
}

void PredictionJsonWriter::Complete() {
  if (state_->request.output_path.empty())
    return;
  if (!state_->begun || state_->committed)
    throw std::logic_error("prediction JSON is not open");
  state_->stream << "]}\n";
  state_->stream.close();
  std::filesystem::rename(state_->temporary, state_->request.output_path);
  state_->committed = true;
}

void print_prediction_summary(const PredictRequest&, const PredictionRunResult& result) {
  std::cout << result.backend_name << ": " << result.processed_images << " images, "
            << result.timing.img_per_s << " img/s\n";
}
}  // namespace mmltk::backend::models::rfdetr
