#include "src/frameworks/serialization/reflected_json.h"
#include "src/backend/models/rfdetr/core/artifact_publication.h"
#include "src/backend/models/rfdetr/core/evaluator.h"
#include "src/common/concurrency/worker_pool.h"
#include "src/backend/models/rfdetr/contract/preset_catalog.h"
#include "src/backend/data/compiled/compiled_dataset.h"
#include "src/backend/data/compiler/dataset_compiler.h"
#include "src/common/io/file_digest.h"
#include "src/common/io/path_publication.h"
#include "src/common/io/staging_directory.h"
#include "src/backend/models/rfdetr/inference/prediction_delivery.h"
#include "src/backend/models/rfdetr/inference/validate.h"
#include "src/backend/models/rfdetr/core/evaluation.h"
#include "src/backend/models/rfdetr/core/model_info.h"
#include "src/backend/models/rfdetr/core/model_state.h"
#include "src/backend/models/rfdetr/core/class_artifact.h"
#include "src/backend/models/rfdetr/core/detail/class_artifact_files.h"
// CLEANUP-IGNORE: This global module fragment declares the direct validation implementation dependencies.
#include <cuda_runtime_api.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <meta>
#include "src/frameworks/reflection/reflection_metadata.h"
#include <type_traits>
#include <nlohmann/json.hpp>
#include <optional>
#include <random>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>
#include <utility>
// CLEANUP-IGNORE: Validation directly imports the implementation owners required by its native pipeline.
#include "src/backend/models/rfdetr/core/runtime.h"
import mmltk.backend.ml.cuda.torch_scope;
import mmltk.backend.models.rfdetr.core.dataset_limit_resolution;
import mmltk.backend.models.rfdetr.inference.prediction;
import mmltk.backend.models.rfdetr.inference.loader;
import mmltk.backend.models.rfdetr.inference.runtime_backend;
import mmltk.backend.models.rfdetr.model_export;
namespace mmltk::backend::models::rfdetr {
namespace runtime = mmltk::backend::ml::runtime;
namespace torch_cuda = mmltk::backend::ml::cuda;
namespace {
struct AlignmentSample final {
 float score = 0.0F;
 std::array<float, 4U> bbox_xyxy{};
};
struct SemanticPredictions final {
 std::vector<float> scores, boxes;
 std::vector<std::int64_t> labels;
 std::vector<float> joint_xy;
 std::vector<EncodedMask> masks;
 void prepare_masks(std::span<const Prediction> detections) {
  masks.resize(detections.size());
  std::size_t retained = 0;
  for (std::size_t index = 0; index < detections.size(); ++index) {
   const auto required = std::max(masks[index].runs.capacity(), detections[index].mask.runs.size());
   if (required > kMaximumPredictionMaskRuns - retained) {
    // Previous high-water capacities can belong to different detections on
    // consecutive images. Drop them together before crossing the image budget.
    masks.clear();
    masks.resize(detections.size());
    break;
   }
   retained += required;
  }
 }
};
[[nodiscard]] ModelArtifactRequest selected_artifact(const ValidateRequest& request, const ResolvedInferenceArtifact& resolved) { return select_inference_artifact(request, resolved); }
[[nodiscard]] ValidationBackendResult evaluate_backend(const ValidateRequest& request, const ResolvedInferenceArtifact& artifact,
 const std::shared_ptr<const mmltk::backend::data::CompiledDataset>& source, std::optional<EvaluationDatasetOwner>& dataset, PredictionSession& prediction_session,
 mmltk::common::concurrency::WorkerPool& workers, std::vector<std::optional<AlignmentSample>>* captured_predictions, const runtime::BorrowedCommandStream command_stream,
 const ValidationDelivery& delivery, std::span<const std::uint32_t> samples) {
 PredictRequest predict;
 static_cast<ModelArtifactRequest&>(predict) = selected_artifact(request, artifact);
 static_cast<InferenceExecutionConfig&>(predict) = request;
 predict.source_kind = PredictSourceKind::CompiledDataset;
 predict.backend = artifact.kind;
 predict.deployment=request.deployment;
 predict.batch_size = request.batch_size;
 predict.lanes = request.lanes;
 predict.max_dets_per_image = request.candidate_count;
 const auto evaluation_cap = resolve_evaluation_max_dets(request.eval_max_dets);
 predict.output_path = request.report_json_path.empty() ? request.compiled_path.parent_path() / "validation_predictions.json" : request.report_json_path;
 predict.progress_bar = request.log_mode == ValidationLogMode::Interactive;
 predict.limit_images = request.limit_images;
 predict.include_masks = false;
 std::vector<std::uint32_t> evaluator_order, model_order;
 std::unique_ptr<SemanticPredictions[]> receipts;
 std::optional<EvaluationMatchQueue> matches;
 std::vector<std::vector<mmltk::backend::data::catalog::JointIndex>> evaluator_joints, model_joints;
 std::size_t joint_capacity = 0;
 bool keypoints = false;
 std::vector<Prediction> ground_truth;
 bool masks = false;
 const auto is_sample = [&](std::int64_t index) { return std::in_range<std::uint32_t>(index) && std::ranges::binary_search(samples, static_cast<std::uint32_t>(index)); };
 const auto predictions = prediction_session.RunResolved(predict, artifact, command_stream,
  {
   .stop = delivery.stop,
   .demand =
    [&](std::int64_t index) {
  const bool selected = delivery.sample && is_sample(index);
  return PredictionDemand{.native_pixels = selected, .encoded_masks = masks, .preview_masks = selected};
 },
   .begin =
    [&](const PredictionRunResult& result) {
  if (result.class_domain != mmltk::backend::data::catalog::ClassReferenceDomain::Foreground || !result.class_catalog)
   throw std::invalid_argument("semantic evaluation requires a fully bound model class layout");
  const auto mode = resolve_evaluation_metric_set(*source, delivery.mask_metrics && result.masks_available, result.artifacts.config.has_keypoints());
  keypoints = mode == EvaluationMetricSet::BBoxAndKeypoint;
  masks = mode == EvaluationMetricSet::BBoxAndMask;
  if (!dataset || dataset->facts().metric_set != mode)
   dataset.emplace(*source, mode);
  else
   dataset->clear_predictions();
  if (request.limit_images != 0U) dataset->limit_images(request.limit_images);
  evaluator_order = result.class_catalog->permutation_to(*dataset->class_catalog());
  model_order.resize(evaluator_order.size());
  evaluator_joints.resize(evaluator_order.size());
  model_joints.resize(evaluator_order.size());
  for (std::size_t category = 0; category < evaluator_order.size(); ++category) {
   const auto destination = evaluator_order[category];
   model_order[destination] = static_cast<std::uint32_t>(category);
   evaluator_joints[category] = mmltk::backend::data::catalog::keypoint_permutation(result.class_catalog->keypoints(category), dataset->class_catalog()->keypoints(destination));
   model_joints[destination] = mmltk::backend::data::catalog::keypoint_permutation(dataset->class_catalog()->keypoints(destination), result.class_catalog->keypoints(category));
   joint_capacity = std::max(joint_capacity, evaluator_joints[category].size());
  }
  const auto capacity = std::max<std::size_t>(1, std::min({dataset->image_count(), workers.size() + 1, std::max<std::size_t>(request.prefetch_factor, result.execution.aggregate_round_images)}));
  receipts = std::make_unique<SemanticPredictions[]>(capacity);
  matches.emplace(*dataset, capacity);
 },
   .completed =
    [&](const PredictionRecord& record, PredictionPixels pixels, const runtime::AnalysisAnnotationStorage& annotations) {
  if (matches->full()) static_cast<void>(matches->reduce_oldest());
  auto& input = receipts[matches->next_slot()];
  input.scores.clear();
  input.labels.clear();
  input.boxes.clear();
  input.scores.reserve(record.detections.size());
  input.labels.reserve(record.detections.size());
  input.boxes.reserve(record.detections.size() * 4U);
  std::optional<KeypointPredictionView> points;
  if (keypoints) {
   const auto stride = static_cast<std::ptrdiff_t>(joint_capacity) * KeypointPredictionView::joint_stride;
   const auto count = record.detections.size();
   input.joint_xy.resize(count && stride ? checked_prediction_extent(count, stride, kMaximumPredictionTensorBytes / sizeof(float)) : 0);
   points.emplace(input.joint_xy.data(), stride, joint_capacity);
  }
  if (masks) input.prepare_masks(record.detections);
  std::size_t prediction_index = 0;
  for (const auto& detection : record.detections) {
   input.scores.push_back(detection.score);
   if (detection.class_domain != mmltk::backend::data::catalog::ClassReferenceDomain::Foreground || detection.class_reference < 0 ||
       static_cast<std::size_t>(detection.class_reference) >= evaluator_order.size())
    throw std::invalid_argument("invalid semantic evaluator class reference");
   input.labels.push_back(evaluator_order[detection.class_reference]);
   input.boxes.insert(input.boxes.end(), detection.bbox_xyxy.begin(), detection.bbox_xyxy.end());
   if (points) {
    const auto& mapping = evaluator_joints[detection.class_reference];
    if (detection.keypoints.size() != mapping.size()) throw std::invalid_argument("prediction keypoint names/extent differs from admitted schema");
    for (std::size_t joint = 0; joint < mapping.size(); ++joint) {
     const auto& point = detection.keypoints[joint];
     const auto offset = prediction_index * points->prediction_stride + mapping[joint] * KeypointPredictionView::joint_stride;
     input.joint_xy[offset] = point.x;
     input.joint_xy[offset + 1] = point.y;
    }
   }
   if (masks) {
    if (!detection.has_mask) throw std::invalid_argument("encoded evaluation masks do not match compiled geometry");
    input.masks[prediction_index] = detection.mask;
   }
   ++prediction_index;
  }
  matches->submit(
   workers, 1, [&input, dataset_index = record.dataset_index, image_id = static_cast<int>(record.image_id), evaluation_cap, points](const EvaluationDatasetOwner& evaluator, std::size_t) {
   return evaluator.match_predictions(dataset_index, {image_id, input.scores.data(), input.labels.data(), input.boxes.data(), input.scores.size()}, {}, evaluation_cap, input.masks, points);
  });
  if (delivery.sample && is_sample(record.dataset_index)) {
   ground_truth.clear();
   const auto sample_index = static_cast<std::uint32_t>(record.dataset_index);
   const auto entry = source->annotations(sample_index);
   for (std::size_t ordinal = 0; ordinal < entry.labels.size(); ++ordinal) {
    const auto& packed = entry.labels[ordinal];
    Prediction gt;
    gt.image_id = static_cast<int>(record.image_id);
    // GT is expressed in the producing sample catalog, while metrics
    // consume the already-admitted model-to-dataset permutation.
    gt.class_reference = static_cast<int>(model_order[packed.class_id]);
    gt.bbox_xyxy = {static_cast<float>(packed.bbox_x1), static_cast<float>(packed.bbox_y1), static_cast<float>(packed.bbox_x2), static_cast<float>(packed.bbox_y2)};
    const auto joints = entry.instance_joints(ordinal);
    const auto& mapping = model_joints[packed.class_id];
    if (joints.size() != mapping.size()) throw std::invalid_argument("sample keypoint schema differs");
    gt.keypoints.resize(joints.size());
    gt.keypoint_visibility.resize(joints.size());
    for (std::size_t joint = 0; joint < joints.size(); ++joint) {
     gt.keypoints[mapping[joint]] = {joints[joint].x, joints[joint].y, 0, {}};
     gt.keypoint_visibility[mapping[joint]] = joints[joint].visibility;
    }
    gt.has_mask = packed.has_mask();
    gt.mask.width = source->header().image_width;
    gt.mask.height = source->header().image_height;
    for (std::size_t run = 0; run < packed.mask_rle_pairs; ++run) {
     const auto pair = entry.instance_rle(packed)[run];
     gt.mask.runs.emplace_back(pair.start, pair.length);
     gt.mask.area += pair.length;
    }
    ground_truth.push_back(std::move(gt));
   }
   const auto& image = source->image_entry(sample_index);
   delivery.sample({record, std::move(pixels), annotations, ground_truth, source->geometry(sample_index), image.original_width, image.original_height, source->header().resize_mode});
  }
  if (captured_predictions != nullptr && captured_predictions->size() < request.alignment_images) {
   if (record.detections.empty())
    captured_predictions->push_back(std::nullopt);
   else
    captured_predictions->push_back(AlignmentSample{record.detections.front().score, record.detections.front().bbox_xyxy});
  }
 },
   .progress = delivery.progress,
   .admitted = delivery.admitted,
   .retirement = delivery.retirement,
   .registered_host_operations = delivery.registered_host_operations,
  },
  source, request.prefetch_factor);
 ValidationBackendResult result;
 result.timing = predictions.timing;
 if (matches && matches->pending()) {
  const auto started = std::chrono::steady_clock::now();
  do { static_cast<void>(matches->reduce_oldest()); } while (matches->pending());
  result.timing.seconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
  result.timing.img_per_s = result.timing.seconds > 0 ? static_cast<double>(result.timing.images) / result.timing.seconds : 0;
 }
 result.artifacts = predictions.artifacts;
 result.model_info.backend = artifact.backend_name;
 result.model_info.model_path = artifact.path.string();
 result.model_info.num_queries = predictions.artifacts.config.num_queries;
 result.model_info.num_classes = predictions.artifacts.config.num_classes;
 result.model_info.class_layout = predictions.artifacts.class_layout;
 result.model_info.deployment = predictions.artifacts.deployment;

 if (matches) {
  if (predictions.cancelled) dataset->limit_images(predictions.processed_images);
  result.summary = dataset->evaluate(evaluation_cap, workers, EvaluationDetailRetention::Detailed);
  result.details = dataset->take_details();
  result.class_catalog = dataset->class_catalog();
 } else if (!predictions.cancelled)
  throw std::logic_error("validation did not admit an evaluator");
 result.summary.model_detection_budget = static_cast<std::uint32_t>(predictions.candidate_count);
 return result;
}
// The report is a genuinely distinct external JSON form. Derive its fields
// from the metric contract so additional summary facts have one declaration.
template <class T>
[[nodiscard]] nlohmann::json metric_json(const T& value) {
 if constexpr (std::is_arithmetic_v<T>)
  return value;
 else if constexpr (requires {
                     value.has_value();
                     *value;
                    })
  return value ? metric_json(*value) : nlohmann::json(nullptr);
 else if constexpr (requires {
                     value.begin();
                     value.end();
                    }) {
  auto result = nlohmann::json::array();
  for (const auto& item : value) result.push_back(metric_json(item));
  return result;
 } else {
  auto result = nlohmann::json::object();
  template for (constexpr auto member : std::define_static_array(std::meta::nonstatic_data_members_of(^^T, std::meta::access_context::current()))) {
   result[std::string(std::meta::identifier_of(member))] = metric_json(value.[:member:]);
  }
  return result;
 }
}
[[nodiscard]] std::vector<std::string> evaluation_order(const std::string& value) {
 std::vector<std::string> result;
 std::istringstream stream(value);
 for (std::string backend; std::getline(stream, backend, ',');) {
  if ((backend != "weights" && backend != "onnx" && backend != "tensorrt") || std::ranges::find(result, backend) != result.end()) {
   throw std::invalid_argument("RF-DETR eval_order contains an invalid backend");
  }
  result.push_back(std::move(backend));
 }
 if (result.empty()) { throw std::invalid_argument("RF-DETR eval_order is empty"); }
 return result;
}
}  // namespace
struct ValidationSession::State final {
 mmltk::frameworks::gpu::TerminalCudaRetirementOwner terminal{1U};
 mmltk::frameworks::gpu::TerminalCudaRetirementLease lease = mmltk::frameworks::gpu::ReserveTerminalCudaLease(terminal);
 std::array<PredictionSession, 3U> predictions;
 // At most three selected artifacts and one consumed source; no batch-time I/O.
 std::array<std::shared_ptr<const ClassArtifactAdmission>, 4U> admissions;
 [[nodiscard]] PredictionSession& For(const InferenceArtifactKind kind) noexcept { return predictions[static_cast<std::size_t>(kind)]; }
 [[nodiscard]] PredictionSession* UnsafeChild() noexcept {
  for (auto& prediction : predictions)
   if (prediction.HasUnsafeCustody()) return &prediction;
  return nullptr;
 }
 [[nodiscard]] ValidationRunResult Run(ValidateRequest& options, runtime::BorrowedCommandStream command_stream, const ValidationDelivery& delivery);
};
ValidationSession::ValidationSession() : state_(std::make_shared<State>()) {}
ValidationSession::~ValidationSession() { static_cast<void>(Close()); }
mmltk::backend::ml::runtime::RuntimeStatus ValidationSession::Close() noexcept {
 if (!state_) return failure_;
 auto* failed = state_->UnsafeChild();
 for (auto& prediction : state_->predictions) {
  const auto status = prediction.Close();
  if (status == runtime::kRuntimeSuccess) continue;
  // A sibling's cleanup may also fail after a child has already retired.
  failure_ = failed && failed != &prediction ? failed->Close() : status;
  auto lease = std::move(state_->lease);
  std::move(lease).Install(mmltk::frameworks::gpu::TerminalCudaCustody::Share(std::move(state_)), static_cast<cudaError_t>(failure_));
  return failure_;
 }
 return runtime::kRuntimeSuccess;
}
ValidateRequest finalize_validate_request(ValidateRequest request) {
 validate_validate_request(request);
 request.compiled_path = std::filesystem::absolute(request.compiled_path);
 if (!request.source_dir.empty()) {
  request.source_dir = std::filesystem::absolute(request.source_dir);
  if (request.split.empty()) request.split = request.compiled_path.stem().string();
  if (request.split.empty() || request.split == "." || request.split == ".." || std::filesystem::path(request.split).filename() != request.split)
   throw std::invalid_argument("validation compilation requires a source split name");
 }
 return request;
}
ValidationRunResult run_validation(const ValidateRequest& request) {
 ValidationSession session;
 const auto stream = torch_cuda::current_torch_cuda_stream(request.device_id);
 return session.Run(request, {.native_handle = stream, .valid = true});
}
ValidationRunResult ValidationSession::Run(const ValidateRequest& request, const runtime::BorrowedCommandStream command_stream, const ValidationDelivery& delivery) {
 if (state_ && state_->UnsafeChild()) static_cast<void>(Close());
 if (!state_) throw runtime::CudaOperationError{failure_, "validation session retirement failed"};
 if (delivery.stop.stop_requested()) return {.cancelled = true};
 if (!command_stream) throw std::invalid_argument("RF-DETR validation command stream is invalid");
 auto options = finalize_validate_request(request);
 ValidationRunResult result;
 struct BoundValidationCall final {
  State* state;
  ValidateRequest* options;
  runtime::BorrowedCommandStream command_stream;
  ValidationRunResult* result;
  const ValidationDelivery* delivery;
 } call{
  .state = state_.get(),
  .options = &options,
  .command_stream = command_stream,
  .result = &result,
  .delivery = &delivery,
 };
 try {
  torch_cuda::run_on_torch_cuda_stream(options.device_id, command_stream.native_handle, &call, [](void* opaque) {
   auto& bound = *static_cast<BoundValidationCall*>(opaque);
   *bound.result = bound.state->Run(*bound.options, bound.command_stream, *bound.delivery);
  });
 } catch (const ArtifactPublicationCancelled&) { result.cancelled = true; }
 return result;
}
ValidationRunResult ValidationSession::State::Run(ValidateRequest& options, const runtime::BorrowedCommandStream command_stream, const ValidationDelivery& delivery) {
 struct PreparedArtifact final {
  ResolvedInferenceArtifact artifact;
  std::shared_ptr<const mmltk::common::io::FileDigests> file{};
  std::string preset_name{};
  bool deployment_published=false;
 };
 std::vector<PreparedArtifact> artifacts;
 const auto deployment_target=options.deployment_backend==InferenceArtifactKind::Onnx ? "onnx" : "tensorrt";
 const auto order=evaluation_order(options.eval_order);
 if (options.deployment && (options.deployment_backend==InferenceArtifactKind::Weights || !std::ranges::contains(order,deployment_target)))
  throw std::invalid_argument("requested deployment backend must be an ONNX or TensorRT member of eval order");
 delivery.selection.RequireNamedSourcesUnchanged(delivery.stop);
 for (const auto& requested : order) artifacts.push_back({resolve_inference_artifact(options, requested,options.deployment && requested==deployment_target)});
 const bool materialize = options.tensorrt_path.empty() && !options.save_engine_path.empty();
 std::optional<ArtifactDestination> observation;
 if (materialize) observation=ArtifactDestination::Observe(options.save_engine_path, delivery.stop);
 std::optional<PreparedArtifact> consumed_source;
 const bool deploy_engine=options.deployment && options.deployment_backend==InferenceArtifactKind::TensorRt;
 if (materialize) consumed_source = PreparedArtifact{resolve_inference_artifact(options, "tensorrt",deploy_engine)};
 std::optional<ModelClassDescriptor> selected_descriptor;
 std::optional<mmltk::common::io::FileSnapshot> selected_snapshot;
 if (!options.class_layout_path.empty()) {
  selected_snapshot = mmltk::common::io::FileSnapshot::Read(options.class_layout_path);
  selected_descriptor = detail::read_class_descriptor(options.class_layout_path);
  selected_snapshot->RequireUnchanged(options.class_layout_path);
 }
 auto previous_admissions = std::exchange(admissions, {});
 // Descriptor routing needs only digest facts. Companion admission stays at
 // each backend's existing execution boundary, preserving partial progress.
 const auto file_for = [&](PreparedArtifact& prepared) {
  if (prepared.file) return prepared.file;
  const auto path = mmltk::common::io::resolved_file_entry(prepared.artifact.path);
  if (delivery.selection.proof && mmltk::common::io::resolved_file_entry(delivery.selection.proof->artifact_path()) == path) {
   delivery.selection.RequireNamedSourcesUnchanged(delivery.stop);
   return prepared.file=delivery.selection.proof->file();
  }
  for (const auto& other : artifacts)
   if (other.file && mmltk::common::io::resolved_file_entry(other.artifact.path) == path) return prepared.file = other.file;
  if (consumed_source && consumed_source->file && mmltk::common::io::resolved_file_entry(consumed_source->artifact.path) == path) return prepared.file = consumed_source->file;
  const auto snapshot = mmltk::common::io::FileSnapshot::Read(path);
  const auto retained = std::ranges::find_if(previous_admissions, [&](const auto& item) { return item && mmltk::common::io::resolved_file_entry(item->artifact_path()) == path && item->file()->snapshot == snapshot; });
  if (retained != previous_admissions.end()) return prepared.file = (*retained)->file();
  auto digest = mmltk::common::io::try_file_digests(path, true, [&] { return delivery.stop.stop_requested(); });
  if (!digest) throw ArtifactPublicationCancelled{};
  return prepared.file = std::make_shared<const mmltk::common::io::FileDigests>(std::move(*digest));
 };
 const auto descriptor_matches = [&](PreparedArtifact& prepared) { return selected_descriptor && selected_descriptor->artifact_sha256 == mmltk::common::io::sha256_hex(file_for(prepared)->sha256); };
 const auto admit = [&](PreparedArtifact& prepared) {
  const auto proof = file_for(prepared);
  const auto descriptor_path = descriptor_matches(prepared) ? options.class_layout_path : std::filesystem::path{};
  auto& artifact = prepared.artifact;
  if (delivery.selection.proof && mmltk::common::io::resolved_file_entry(delivery.selection.proof->artifact_path()) == mmltk::common::io::resolved_file_entry(artifact.path)) {
   delivery.selection.RequireNamedSourcesUnchanged(delivery.stop);
   if (!delivery.selection.proof->Matches(artifact.path,descriptor_path,delivery.stop)) throw std::runtime_error("validation source differs from selected model admission");
   artifact.admission=delivery.selection.proof;
   artifact.verify_selection=delivery.selection.verify_sources;
  }
  for (const auto* candidates : {&admissions, &previous_admissions}) {
   if (artifact.admission) break;
   const auto found = std::ranges::find_if(*candidates, [&](const auto& item) {
    return item && item->file() == proof && item->Matches(artifact.path, descriptor_path, delivery.stop);
   });
   if (found != candidates->end()) {
    artifact.admission = *found;
    break;
   }
  }
  if (!artifact.admission) artifact.admission = std::make_shared<const ClassArtifactAdmission>(artifact.path, descriptor_path, proof, delivery.stop);
  artifact.admission->RequireUnchanged(delivery.stop);
  if (std::ranges::find(admissions, artifact.admission) == admissions.end()) {
   const auto available = std::ranges::find_if(admissions, [](const auto& item) { return !item; });
   if (available == admissions.end()) throw std::logic_error("validation artifact admission capacity exceeded");
   *available = artifact.admission;
  }
  if (selected_snapshot) selected_snapshot->RequireUnchanged(options.class_layout_path);
 };
 bool source_descriptor_matches = false;
 if (selected_descriptor) {
  bool matched = false;
  for (auto& artifact : artifacts) matched = descriptor_matches(artifact) || matched;
  if (consumed_source) source_descriptor_matches = descriptor_matches(*consumed_source);
  if (!matched && !source_descriptor_matches) throw std::invalid_argument("selected class descriptor does not bind any consumed or selected validation artifact");
  selected_snapshot->RequireUnchanged(options.class_layout_path);
 }
 if (materialize) {
  BuildEngineRequest build;
  static_cast<ModelArtifactRequest&>(build) = options;
  build.weights_path.clear();
  build.tensorrt_path.clear();
  build.output_path = options.save_engine_path;
  build.device_id = options.device_id;
  if (!deploy_engine && options.precision == ComputePrecision::BFloat16) throw std::invalid_argument("BF16 validation requires native weights; TensorRT engine preparation supports FP32 or FP16");
  if (selected_descriptor && !source_descriptor_matches) build.class_layout_path.clear();
  admit(*consumed_source);
  if (build.preset_name.empty()) {
   if (const auto* preset = infer_model_preset_from_path(consumed_source->artifact.path)) build.preset_name = preset->preset_name;
  }
  build.as_supplied=true;
  std::unique_ptr<DeploymentGraph> graph;
  if (deploy_engine) {
   ExportOnnxRequest conversion;
   static_cast<ModelArtifactRequest&>(conversion)=select_inference_artifact(options,consumed_source->artifact);
   conversion.class_layout_path=build.class_layout_path;
   conversion.device_id=build.device_id;
   conversion.deployment=*options.deployment;
   graph=DeploymentGraph::FromModel(conversion,{consumed_source->artifact.admission,consumed_source->artifact.verify_selection},command_stream,delivery.stop);
  } else {
   validate_build_engine_request(build);
   graph=std::make_unique<DeploymentGraph>(build.onnx_path,consumed_source->artifact.admission,std::nullopt,delivery.stop);
  }
  auto& source=*graph;
  std::vector<std::filesystem::path> inputs{options.class_layout_path};
  for (const auto& artifact : artifacts) inputs.append_range(class_artifact_paths(artifact.artifact.path));
  source.RequireDestinations(std::array{build.output_path},{},inputs);
  std::shared_ptr<const ClassArtifactAdmission> installed;
  try {
   auto compiled=source.Compile(build.output_path,build.device_id,command_stream,build.resolution,{},delivery.stop,{},{},[&]{
    delivery.selection.RequireNamedSourcesUnchanged(delivery.stop);
    if (selected_snapshot) selected_snapshot->RequireUnchanged(options.class_layout_path);
   },std::move(observation), &installed);
   const auto status=compiled->Close();
   if (status != runtime::kRuntimeSuccess) throw runtime::CudaOperationError(status,"RF-DETR validation engine close");
  } catch (const ArtifactPublicationCancelled&) { if (!delivery.stop.stop_requested()) throw; }
  if (delivery.stop.stop_requested()) return {.cancelled = true};
  options.tensorrt_path = std::filesystem::absolute(options.save_engine_path);
  for (auto& prepared : artifacts)
   if (prepared.artifact.kind==InferenceArtifactKind::TensorRt && prepared.artifact.build_source) {
    prepared = PreparedArtifact{resolve_inference_artifact(options, "tensorrt")};
    prepared.preset_name = build.preset_name;
    prepared.deployment_published=deploy_engine;
    prepared.artifact.admission = installed;
    prepared.file = installed->file();
    prepared.artifact.verify_selection = [selected = delivery.selection, verify = source.SourceVerifier()](std::stop_token token) {
     selected.RequireNamedSourcesUnchanged(token);
     verify(token);
    };
   }
 }
 if (delivery.stop.stop_requested()) return {.cancelled = true};
 if (options.recompile || (!std::filesystem::exists(options.compiled_path) && !options.source_dir.empty())) {
  std::filesystem::create_directories(options.compiled_path.parent_path());
  mmltk::common::io::StagingDirectory staging{options.compiled_path, ".", ".compile-XXXXXX", "stage validation dataset"};
  mmltk::backend::data::CompilerConfig config;
  config.source_dir = options.source_dir.string();
  config.output_dir = staging.path().string();
  config.target_width = static_cast<std::uint32_t>(options.resolution);
  config.target_height = static_cast<std::uint32_t>(options.resolution);
  config.resize_mode = options.compile_resize_mode;
  config.resize_method = options.compile_resize_method;
  config.num_workers = options.compile_workers;
  config.cuda_mask_batch_size = options.compile_cuda_mask_batch_size;
  config.cuda_device_id = options.compile_cuda_device_id;
  struct CompileStop final {
   const std::stop_token& stop;
   [[nodiscard]] bool cancelled() const noexcept { return stop.stop_requested(); }
  } stop{delivery.stop};
  const auto cancellation = mmltk::common::concurrency::CancellationObservation::Borrow(stop);
  try {
   auto plan = mmltk::backend::data::DatasetCompiler::prepare(std::move(config), {options.split}, cancellation);
   mmltk::backend::data::DatasetCompiler::compile(plan, 0U, nullptr, cancellation);
  } catch (...) {
   if (delivery.stop.stop_requested()) return {.cancelled = true};
   throw;
  }
  if (delivery.stop.stop_requested()) return {.cancelled = true};
  mmltk::common::io::publish_staged_path_atomically(staging.path() / (options.split + ".bin"), options.compiled_path);
 }
 if (delivery.stop.stop_requested()) return {.cancelled = true};
 const auto source = inference_detail::open_source(options.compiled_path);
 std::optional<EvaluationDatasetOwner> dataset;
 const std::size_t image_count = source->header().num_images;
 const auto population = options.limit_images == 0U ? image_count : std::min(options.limit_images, image_count);
 std::vector<std::uint32_t> samples;
 if (delivery.sample) {
  // Floyd selection uses at most six entries, independent of population.
  std::mt19937_64 random(std::random_device{}());
  const auto count = std::min<std::size_t>(kValidationSampleCapacity, population);
  for (std::size_t index = population - count; index < population; ++index) {
   auto selected = static_cast<std::uint32_t>(std::uniform_int_distribution<std::size_t>(0U, index)(random));
   if (std::ranges::find(samples, selected) != samples.end()) selected = static_cast<std::uint32_t>(index);
   samples.push_back(selected);
  }
  std::ranges::sort(samples);
  std::size_t ordinal = 0, selected = 0;
  for (const auto slot : source->eligible_slots()) {
   if (selected == samples.size()) break;
   if (samples[selected] == ordinal) samples[selected++] = slot;
   ++ordinal;
  }
  if (delivery.samples_selected) delivery.samples_selected(samples, source->class_catalog());
 }
 ValidationRunResult result;
 result.images = population;
 result.categories = source->header().num_classes;
 result.limits.persisted_max_instances_per_image = source->header().max_instances_per_image;
 result.limits.resolved_candidate_count = options.candidate_count;
 result.limits.resolved_eval_max_dets = resolve_evaluation_max_dets(options.eval_max_dets);
 result.limits.candidate_count_automatic = options.candidate_count == 0U;
 result.limits.eval_max_dets_automatic = options.eval_max_dets == 0U;
 std::vector<std::optional<AlignmentSample>> onnx_predictions;
 std::vector<std::optional<AlignmentSample>> tensorrt_predictions;
 std::optional<mmltk::common::concurrency::WorkerPool> workers;
 for (auto& prepared : artifacts) {
  if (delivery.stop.stop_requested()) break;
  admit(prepared);
  const auto& artifact = prepared.artifact;
  auto backend_request = options;
  const bool deploying=options.deployment && artifact.kind==options.deployment_backend;
  if (!deploying || prepared.deployment_published) backend_request.deployment.reset();
  if (!prepared.preset_name.empty()) backend_request.preset_name = prepared.preset_name;
  if (artifact.admission->descriptor_path().empty()) backend_request.class_layout_path.clear();
  result.eval_order.push_back(artifact.backend_name);
  std::vector<std::optional<AlignmentSample>>* captured_result = nullptr;
  switch (artifact.kind) {
   case InferenceArtifactKind::Weights: break;
   case InferenceArtifactKind::Onnx: captured_result = &onnx_predictions; break;
   case InferenceArtifactKind::TensorRt: captured_result = &tensorrt_predictions; break;
   default: throw std::invalid_argument("invalid RF-DETR inference artifact kind");
  }
  if (!workers) {
   // Size CPU matching from the useful prefetch depth. Admission of the
   // requested loader depth remains with the compiled inference loader.
   const auto useful_prefetch = std::min<std::size_t>({population, options.prefetch_factor, std::numeric_limits<int>::max() - 1U});
   const auto config = resolve_runtime_config(options.workers, options.lanes, static_cast<int>(useful_prefetch), options.cpu_affinity, options.device_id, options.numa_node);
   const auto cpu_threads = std::min<std::size_t>(split_runtime_workers(config).cpu_threads, std::max<std::size_t>({1U, population, source->header().num_classes}));
   workers.emplace(cpu_threads, config.cpu_affinity, "rfdvalmatch", 0, &config.execution.placement, false);
  }
  result.backends.emplace(artifact.backend_name, evaluate_backend(backend_request, artifact, source, dataset, For(artifact.kind), *workers, captured_result, command_stream, delivery, samples));
  if (deploying) {
   auto& evaluated = result.backends.at(artifact.backend_name);
   evaluated.model_info.requested_deployment=options.deployment->precision;
   evaluated.requested=options.deployment;
  }
  result.limits.resolved_candidate_count = result.backends.at(artifact.backend_name).summary.model_detection_budget;
 }
 if (const auto onnx = result.backends.find("onnx"); onnx != result.backends.end()) {
  if (const auto trt = result.backends.find("tensorrt"); trt != result.backends.end()) {
   result.delta_tensorrt_minus_onnx = {
    .bbox_ap = trt->second.summary.bbox.ap - onnx->second.summary.bbox.ap,
    .bbox_ap50 = trt->second.summary.bbox.ap50 - onnx->second.summary.bbox.ap50,
    .mask_ap = std::nullopt,
    .mask_ap50 = std::nullopt,
   };
   if (onnx->second.summary.mask && trt->second.summary.mask && onnx->second.summary.mask->available && trt->second.summary.mask->available) {
    result.delta_tensorrt_minus_onnx->mask_ap = trt->second.summary.mask->ap - onnx->second.summary.mask->ap;
    result.delta_tensorrt_minus_onnx->mask_ap50 = trt->second.summary.mask->ap50 - onnx->second.summary.mask->ap50;
   }
   AlignmentStats alignment;
   double score_sum = 0.0;
   double box_sum = 0.0;
   const auto count = std::min({options.alignment_images, onnx_predictions.size(), tensorrt_predictions.size()});
   for (std::size_t index = 0U; index < count; ++index) {
    const auto& lhs = onnx_predictions[index];
    const auto& rhs = tensorrt_predictions[index];
    if (!lhs || !rhs) { continue; }
    const double score = std::abs(static_cast<double>(lhs->score) - rhs->score);
    double box = 0.0;
    for (std::size_t axis = 0U; axis < 4U; ++axis) { box = std::max(box, std::abs(static_cast<double>(lhs->bbox_xyxy[axis] - rhs->bbox_xyxy[axis]))); }
    score_sum += score;
    box_sum += box;
    alignment.top1_score_abs_diff_max = std::max(alignment.top1_score_abs_diff_max, score);
    alignment.top1_box_abs_diff_px_max = std::max(alignment.top1_box_abs_diff_px_max, box);
    ++alignment.images_compared;
   }
   if (alignment.images_compared != 0U) {
    const auto compared = static_cast<double>(alignment.images_compared);
    alignment.top1_score_abs_diff_mean = score_sum / compared;
    alignment.top1_box_abs_diff_px_mean = box_sum / compared;
    result.alignment_probe = alignment;
   }
  }
 }
 result.cancelled = delivery.stop.stop_requested();
 result.FinalizeTiming();
 return result;
}
void ValidationRunResult::FinalizeTiming() {
 processed_images = 0U;
 double total_seconds = 0.0;
 for (const auto& [name, backend] : backends) {
  static_cast<void>(name);
  total_seconds += backend.timing.seconds;
  processed_images += backend.timing.images;
 }
 total_timing = PhaseTiming{
  .seconds = total_seconds,
  .img_per_s = total_seconds > 0.0 ? static_cast<double>(processed_images) / total_seconds : 0.0,
  .images = processed_images,
 };
}
void write_validation_report(const ValidateRequest& request, const ValidationRunResult& result) {
 if (!request.write_report_json || request.report_json_path.empty()) { return; }
 std::array<std::byte, 8192> recipe_buffer{};
 nlohmann::json backends = nlohmann::json::object();
 for (const auto& [name, value] : result.backends) {
  backends[name] = metric_json(value.summary);
  backends[name]["artifact"] = value.model_info.model_path;
  backends[name]["requested_deployment"] = value.model_info.requested_deployment ? std::string(frameworks::reflection::enum_name(*value.model_info.requested_deployment)) : (name == "weights" ? "native" : "as-supplied");
  backends[name]["deployment_request"] = value.requested ? frameworks::serialization::reflected_json(*value.requested, recipe_buffer, {.max_bytes=recipe_buffer.size()}) : nlohmann::json(nullptr);
  backends[name]["deployment"] = value.model_info.deployment ? nlohmann::json::parse(encode_deployment_fact(*value.model_info.deployment)) : nlohmann::json(nullptr);
  backends[name]["seconds"] = value.timing.seconds;
  backends[name]["images_per_second"] = value.timing.img_per_s;
 }
 nlohmann::json report = {
  {"images", result.images},
  {"categories", result.categories},
  {"backends", std::move(backends)},
 };
 std::ofstream stream(request.report_json_path);
 if (!stream) { throw std::runtime_error("failed to open RF-DETR validation report"); }
 stream << report.dump(2);
 stream.close();
 if (!stream) throw std::runtime_error("failed to finish RF-DETR validation report");
}
void print_model_metadata(const ModelInfo& info, std::size_t images, std::size_t categories, ValidationLogMode log_mode) {
 if (log_mode != ValidationLogMode::Interactive) return;
 std::cout << "model[" << info.backend << "]: path=" << info.model_path << " input=" << info.input.name << ' ' << format_shape(info.input.shape) << ' ' << info.input.dtype
           << " requested_deployment=" << (info.requested_deployment ? frameworks::reflection::enum_name(*info.requested_deployment) : "as-supplied")
           << " deployment=" << (info.deployment ? encode_deployment_fact(*info.deployment) : "unknown")
           << " outputs=" << info.outputs.size() << " queries=" << info.num_queries << " classes=" << info.num_classes << " dataset_images=" << images << " dataset_classes=" << categories << '\n';
 for (const TensorInfo& output : info.outputs) { std::cout << "  output: " << output.name << ' ' << format_shape(output.shape) << ' ' << output.dtype << '\n'; }
}
void print_validation_run_summary(const ValidateRequest& request, const ValidationRunResult& result) {
 if (request.log_mode != ValidationLogMode::Interactive) { return; }
 for (const auto& [name, value] : result.backends) {
  std::cout << name << ": bbox AP=";
  if (value.summary.bbox.available)
   std::cout << value.summary.bbox.ap << ", AP50=" << value.summary.bbox.ap50;
  else
   std::cout << "unavailable";
  const auto& caps = value.summary.bbox.detection_limits;
  std::cout << " model budget=" << value.summary.model_detection_budget << " AR caps=" << caps[0] << '/' << caps[1] << '/' << caps[2] << '\n';
 }
}
}  // namespace mmltk::backend::models::rfdetr
