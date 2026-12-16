#include "src/backend/data/compiled/compiled_dataset.h"
#include "src/backend/data/loading/compiled_slice.h"
#include "src/backend/data/loading/compiled_source_reader.h"
#include "src/frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include <cstddef>
#include "src/backend/models/rfdetr/core/gpu_batch_preprocessor.h"
#include "src/backend/ml/cuda/torch_cuda_utils.h"
#include "src/backend/models/rfdetr/core/execution_precision.h"
#include "src/backend/models/rfdetr/core/runtime.h"
#include "src/backend/models/rfdetr/core/sample_output.h"
#include "src/backend/ml/cuda/torch_autocast_scope.h"
#include "src/common/math/checked_arithmetic.h"
#include <c10/core/InferenceMode.h>
#include <random>
#include <spdlog/spdlog.h>
#include "spdmon/spdmon.hpp"
#include "src/backend/models/rfdetr/core/evaluator.h"
#include <ATen/Context.h>
#include <c10/cuda/CUDAGuard.h>
#include <c10/cuda/CUDAStream.h>
#include <cuda_runtime.h>
#include <torch/torch.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <meta>
#include <nlohmann/json.hpp>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>
#include "src/backend/models/rfdetr/core/detection_types.h"
#include "src/backend/models/rfdetr/core/postprocess.h"
#include "src/backend/data/loading/dataset_loader.h"
#include "src/backend/data/loading/dataset_index_schedule.h"
#include "src/backend/models/rfdetr/core/evaluation.h"
#include "src/common/concurrency/concurrency.h"
#include "src/frameworks/gpu/cuda/cuda_priority.h"
#include "src/frameworks/gpu/cuda/cuda_error.h"
#include <torch/types.h>
#include <torch/serialize.h>
#include "detail/evaluation_runtime.h"
#include "detail/target_builder_private.h"
#include "detail/training_lanes.h"
#include "src/backend/models/rfdetr/core/model.h"
#include "src/backend/models/rfdetr/core/inference_lanes.h"
#include "src/backend/models/rfdetr/core/dataset_batch_lease.h"
import mmltk.backend.ml.cuda.gpu_quiescence;
import mmltk.backend.models.rfdetr.core.dataset_limit_resolution;
import mmltk.common.logging.profile_utils;
import mmltk.common.logging.mmltk_logging;
namespace mmltk::backend::models::rfdetr {
using mmltk::common::math::checked_add;
using mmltk::common::math::checked_cast;
struct TrainingEvaluationRunOwner::Impl final {
 explicit Impl(EvaluationRunConfig value) : config(std::move(value)) {
  const auto batches = std::max<std::size_t>(1, config.admitted_batches);
  if (config.batch_capacity == 0U || config.prediction_capacity == 0U || config.lane_count == 0U || config.lane_count > batches || config.matching_workers == 0U || config.device_id < 0) {
   throw std::invalid_argument("evaluation run requires positive fixed capacities and a CUDA device");
  }
  const PredictionBufferConfig buffers{
   checked_cast<std::int64_t>(config.batch_capacity, "evaluation batch capacity exceeds int64_t"),
   checked_cast<std::int64_t>(config.prediction_capacity, "evaluation prediction capacity exceeds int64_t"),
   config.metric_set == EvaluationMetricSet::BBoxAndMask ? std::make_optional(std::make_pair(config.image_height, config.image_width)) : std::nullopt,
   config.device_id,
  };
  const auto matching_slots_per_lane = 1 + (worker_batches() - 1) / config.lane_count;
  const auto slots_per_lane = checked_add(matching_slots_per_lane, 1, "evaluation readback slot count overflows");
  lanes_.reserve(config.lane_count);
  for (std::size_t lane = 0; lane < config.lane_count; ++lane) {
   const auto lane_batches = 1 + (batches - 1 - lane) / config.lane_count;
   lanes_.push_back(EvaluationPredictionLane{
    mmltk::backend::ml::cuda::get_priority_cuda_stream(config.device_id, mmltk::frameworks::gpu::current_cuda_highest_stream_priority()),
    std::make_shared<PredictionBufferSlotPool>(std::min(lane_batches, slots_per_lane), buffers),
   });
  }
  if (config.profile) {
   profile_ = std::make_unique<EvaluationProfileRecord>();
   // Admission drains a full set of forward lanes before it takes the current
   // unsubmitted timing lease. Matching receipts can still hold all their leases.
   const auto timing_slots = checked_add(config.lane_count, receipt_limit(), "evaluation timing slot count overflows");
   timing_pool_ = std::make_unique<EvaluationCudaTimingPool>(std::min(batches, timing_slots));
  }
 }
 ~Impl() { cancel_and_drain(); }
 std::size_t worker_batches() const noexcept { return 1 + (config.matching_workers - 1) / config.batch_capacity; }
 std::size_t receipt_limit() const noexcept { return std::min(std::max<std::size_t>(1, config.admitted_batches), std::max<std::size_t>(2, worker_batches())); }
 void begin() {
  if (!lane_futures_.empty() || (matches_ && matches_->pending()) || !unsubmitted_timing_.empty() || !lane_timing_.empty() || !encoding_timing_.empty())
   throw std::logic_error("evaluation run cannot restart with outstanding work");
  if (!dataset_) throw std::logic_error("evaluation run requires a loaded dataset");
  dataset_->clear_predictions();
  progress_ = {};
  terminal_.reset();
  lane_timing_.clear();
  encoding_timing_.clear();
  if (profile_) {
   profile_->transferred_bytes = 0U;
   profile_->mask_transferred_bytes = 0U;
   profile_->peak_in_flight_tasks = 0U;
   profile_->peak_in_flight_slots = 0U;
   profile_->loader_wait_seconds = 0.0;
   profile_->preprocessing_seconds = 0.0;
   profile_->model_forward_seconds = 0.0;
   profile_->postprocess_seconds = 0.0;
   profile_->d2h_wait_nanoseconds.store(0U, std::memory_order_relaxed);
   profile_->cpu_encode_nanoseconds.store(0U, std::memory_order_relaxed);
   profile_->cpu_match_nanoseconds.store(0U, std::memory_order_relaxed);
   profile_->final_sort_ap_nanoseconds.store(0U, std::memory_order_relaxed);
   profile_->iou_candidate_count.store(0U, std::memory_order_relaxed);
   profile_->mask_iou_candidate_count.store(0U, std::memory_order_relaxed);
   profile_->mask_task_count.store(0U, std::memory_order_relaxed);
  }
 }
 void cancel_and_drain() noexcept {
  if (progress_.terminal) return;
  progress_.cancelled = true;
  while (!lane_futures_.empty()) {
   std::future<StagedPredictionBatch> future = std::move(lane_futures_.front());
   lane_futures_.pop_front();
   try {
    static_cast<void>(future.get());
   } catch (...) {}
  }
  if (matches_) matches_->cancel();
  if (timing_pool_) {
   for (auto& lease : unsubmitted_timing_) timing_pool_->release(lease);
   for (auto& lease : lane_timing_) timing_pool_->release(lease);
   for (auto& lease : encoding_timing_) timing_pool_->release(lease);
  }
  unsubmitted_timing_.clear();
  lane_timing_.clear();
  encoding_timing_.clear();
  progress_.in_flight_batches = 0U;
  if (!terminal_) { terminal_ = EvaluationRunTerminal{{}, progress_.completed_images, dataset_ ? dataset_->category_count() : 0U, true}; }
  progress_.terminal = true;
 }
 void update_profile_peaks() noexcept {
  if (!profile_) return;
  const auto task_count = lane_futures_.size() + matches_->pending_images();
  profile_->peak_in_flight_tasks = std::max(profile_->peak_in_flight_tasks, task_count);
  profile_->peak_in_flight_slots = std::max(profile_->peak_in_flight_slots, lane_futures_.size() + matches_->pending());
 }
 void write_profile() const {
  const EvaluationDatasetOwner::Facts facts = dataset_->facts();
  const auto seconds = [](const std::uint64_t nanoseconds) { return static_cast<double>(nanoseconds) / 1.0e9; };
  const double total_wall_seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - profile_->started_at).count();
  const nlohmann::json payload{
   {"event", "rfdetr.validation.pass"},
   {"event_source", profile_->event_source},
   {"validation_pass", profile_->validation_pass ? nlohmann::json(*profile_->validation_pass) : nlohmann::json(nullptr)},
   {"epoch", profile_->validation_pass ? nlohmann::json(*profile_->validation_pass) : nlohmann::json(nullptr)},
   {"model_source", profile_->model_source},
   {"batch_size", profile_->batch_size},
   {"image_height", profile_->image_height},
   {"image_width", profile_->image_width},
   {"query_count", profile_->query_count},
   {"persisted_max_instances_per_image", profile_->persisted_max_instances_per_image},
   {"resolved_query_count", profile_->resolved_query_count},
   {"backend_query_count", profile_->backend_query_count},
   {"resolved_detection_cap", profile_->resolved_detection_cap},
   {"query_count_automatic", profile_->query_count_automatic},
   {"detection_cap_automatic", profile_->detection_cap_automatic},
   {"class_count", profile_->class_count},
   {"precision", profile_->precision},
   {"box_precision", profile_->box_precision},
   {"expected_precision", profile_->expected_precision},
   {"sdp_backends", {{"flash", profile_->sdp_flash_enabled}, {"memory_efficient", profile_->sdp_mem_efficient_enabled}, {"math", profile_->sdp_math_enabled}, {"cudnn", profile_->sdp_cudnn_enabled}}},
   {"metric_mode", evaluation_metric_set_name(facts.metric_set)},
   {"image_count", dataset_->image_count()},
   {"prediction_count", facts.prediction_count},
   {"ground_truth_count", facts.ground_truth_count},
   {"iou_candidate_count", profile_->iou_candidate_count.load(std::memory_order_relaxed)},
   {"mask_iou_candidate_count", profile_->mask_iou_candidate_count.load(std::memory_order_relaxed)},
   {"mask_task_count", profile_->mask_task_count.load(std::memory_order_relaxed)},
   {"transferred_bytes", profile_->transferred_bytes},
   {"mask_transferred_bytes", profile_->mask_transferred_bytes},
   {"mask_rle_pairs_loaded", facts.mask_rle_pair_count},
   {"peak_in_flight_tasks", profile_->peak_in_flight_tasks},
   {"peak_in_flight_slots", profile_->peak_in_flight_slots},
   {"phases",
    {{"loader_wait_seconds", profile_->loader_wait_seconds}, {"preprocessing_seconds", profile_->preprocessing_seconds}, {"model_forward_seconds", profile_->model_forward_seconds},
     {"postprocess_seconds", profile_->postprocess_seconds}, {"d2h_wait_seconds", seconds(profile_->d2h_wait_nanoseconds.load(std::memory_order_relaxed))},
     {"cpu_encode_seconds", seconds(profile_->cpu_encode_nanoseconds.load(std::memory_order_relaxed))}, {"cpu_match_seconds", seconds(profile_->cpu_match_nanoseconds.load(std::memory_order_relaxed))},
     {"final_sort_ap_seconds", seconds(profile_->final_sort_ap_nanoseconds.load(std::memory_order_relaxed))}, {"total_wall_seconds", total_wall_seconds}}},
  };
  std::ofstream stream(profile_->jsonl_path, std::ios::app);
  if (!stream.is_open()) throw std::runtime_error("failed to append RF-DETR validation profile: " + profile_->jsonl_path.string());
  stream << payload.dump() << '\n';
 }
 const EvaluationRunConfig config;
 std::unique_ptr<EvaluationDatasetOwner> dataset_;
 std::vector<EvaluationPredictionLane> lanes_;
 std::deque<std::future<StagedPredictionBatch>> lane_futures_;
 std::unique_ptr<EvaluationMatchQueue> matches_;
 std::unique_ptr<EvaluationCudaTimingPool> timing_pool_;
 std::deque<EvaluationCudaTimingLease> unsubmitted_timing_;
 std::deque<EvaluationCudaTimingLease> lane_timing_;
 std::deque<EvaluationCudaTimingLease> encoding_timing_;
 std::unique_ptr<EvaluationProfileRecord> profile_;
 EvaluationRunProgress progress_{};
 std::optional<EvaluationRunTerminal> terminal_;
};
TrainingEvaluationRunOwner::TrainingEvaluationRunOwner(EvaluationRunConfig config) : impl_(std::make_unique<Impl>(std::move(config))) {}
TrainingEvaluationRunOwner::~TrainingEvaluationRunOwner() = default;
TrainingEvaluationRunOwner::TrainingEvaluationRunOwner(TrainingEvaluationRunOwner&&) noexcept = default;
TrainingEvaluationRunOwner& TrainingEvaluationRunOwner::operator=(TrainingEvaluationRunOwner&&) noexcept = default;
void TrainingEvaluationRunOwner::begin() { impl_->begin(); }
void TrainingEvaluationRunOwner::cancel() noexcept { impl_->cancel_and_drain(); }
EvaluationRunProgress TrainingEvaluationRunOwner::progress() const noexcept { return impl_->progress_; }
std::optional<EvaluationRunTerminal> TrainingEvaluationRunOwner::terminal() const { return impl_->terminal_; }
void TrainingEvaluationRunOwner::load_dataset(const mmltk::backend::data::CompiledDataset& source) {
 if (!impl_->lane_futures_.empty() || (impl_->matches_ && impl_->matches_->pending())) { throw std::logic_error("evaluation dataset cannot change while work is in flight"); }
 auto dataset = std::make_unique<EvaluationDatasetOwner>(source, impl_->config.metric_set);
 impl_->matches_ = std::make_unique<EvaluationMatchQueue>(*dataset, impl_->receipt_limit());
 impl_->dataset_ = std::move(dataset);
}
EvaluationDatasetOwner& TrainingEvaluationRunOwner::dataset() noexcept { return *impl_->dataset_; }
const EvaluationDatasetOwner& TrainingEvaluationRunOwner::dataset() const noexcept { return *impl_->dataset_; }
std::size_t TrainingEvaluationRunOwner::pending_lane_count() const noexcept { return impl_->lane_futures_.size(); }
std::size_t TrainingEvaluationRunOwner::pending_encoding_count() const noexcept { return impl_->matches_ ? impl_->matches_->pending() : 0U; }
std::size_t TrainingEvaluationRunOwner::prediction_slot_capacity(std::size_t lane) const { return impl_->lanes_.at(lane).slot_pool->capacity(); }
std::size_t TrainingEvaluationRunOwner::encoding_capacity() const noexcept { return impl_->matches_ ? impl_->matches_->capacity() : 0U; }
bool TrainingEvaluationRunOwner::encoding_full() const noexcept { return impl_->matches_ && impl_->matches_->full(); }
bool TrainingEvaluationRunOwner::profiling() const noexcept { return impl_->profile_ != nullptr; }
void TrainingEvaluationRunOwner::configure_profile(EvaluationProfileSetup setup) {
 if (!impl_->profile_) throw std::logic_error("evaluation profiling is disabled");
 static_cast<EvaluationProfileSetup&>(*impl_->profile_) = std::move(setup);
 impl_->profile_->precision = "unknown";
 impl_->profile_->box_precision = "unknown";
 capture_sdp_backend_flags(*impl_->profile_);
 impl_->profile_->resolved_query_count = impl_->profile_->query_count;
 impl_->profile_->backend_query_count = impl_->profile_->query_count;
}
void TrainingEvaluationRunOwner::record_loader_wait(const double seconds) noexcept {
 if (impl_->profile_) impl_->profile_->loader_wait_seconds += seconds;
}
void TrainingEvaluationRunOwner::record_timing_start(const EvaluationCudaTimingLease lease, const EvaluationCudaBatchTiming::Phase phase, void* stream) {
 if (lease) lease.timing->record_start(phase, static_cast<cudaStream_t>(stream));
}
void TrainingEvaluationRunOwner::record_timing_stop(const EvaluationCudaTimingLease lease, const EvaluationCudaBatchTiming::Phase phase, void* stream) {
 if (lease) lease.timing->record_stop(phase, static_cast<cudaStream_t>(stream));
}
void TrainingEvaluationRunOwner::record_model_output(std::string precision, std::string box_precision, const std::size_t query_count, const std::size_t class_count) {
 if (!impl_->profile_) return;
 impl_->profile_->precision = std::move(precision);
 impl_->profile_->box_precision = std::move(box_precision);
 impl_->profile_->query_count = query_count;
 impl_->profile_->backend_query_count = query_count;
 impl_->profile_->class_count = class_count;
}
EvaluationCudaTimingLease TrainingEvaluationRunOwner::acquire_timing() {
 if (!impl_->timing_pool_) return {};
 EvaluationCudaTimingLease lease = impl_->timing_pool_->acquire();
 try {
  impl_->unsubmitted_timing_.push_back(lease);
 } catch (...) {
  impl_->timing_pool_->release(lease);
  throw;
 }
 return lease;
}
PredictionBufferLease TrainingEvaluationRunOwner::acquire_next_prediction_slot() {
 // The existing lane/encoding drain bounds leave a free slot for the next
 // round-robin submission. Its metadata and pinned tensors share one lease.
 const std::size_t lane_index = impl_->progress_.submitted_batches % impl_->lanes_.size();
 return impl_->lanes_[lane_index].slot_pool->acquire();
}
void TrainingEvaluationRunOwner::submit(mmltk::common::concurrency::WorkerPool& lane_pool, EvaluationLaneWork work, EvaluationCudaTimingLease timing) {
 if (pending_lane_count() == impl_->lanes_.size()) throw std::logic_error("evaluation readback submission capacity exhausted");
 const std::size_t lane_index = impl_->progress_.submitted_batches % impl_->lanes_.size();
 EvaluationPredictionLane& lane = impl_->lanes_[lane_index];
 if (static_cast<bool>(timing) != profiling() ||
     (timing && (impl_->unsubmitted_timing_.empty() || impl_->unsubmitted_timing_.front().slot_index != timing.slot_index || impl_->unsubmitted_timing_.front().timing != timing.timing))) {
  throw std::logic_error("evaluation timing custody was not acquired by this run");
 }
 // Reserve both owning records before admitting a task. Assignment of its
 // future is noexcept, so no submitted work can escape queue custody.
 impl_->lane_futures_.emplace_back();
 try {
  if (timing) impl_->lane_timing_.push_back(timing);
 } catch (...) {
  impl_->lane_futures_.pop_back();
  throw;
 }
 try {
  impl_->lane_futures_.back() = lane_pool.enqueue([&lane, work = std::move(work)]() mutable {
   auto owned_work = std::move(work);
   return owned_work(lane);
  });
 } catch (...) {
  if (timing) impl_->lane_timing_.pop_back();
  impl_->lane_futures_.pop_back();
  throw;
 }
 if (timing) impl_->unsubmitted_timing_.pop_front();
 ++impl_->progress_.submitted_batches;
 ++impl_->progress_.in_flight_batches;
 impl_->update_profile_peaks();
}
void TrainingEvaluationRunOwner::drain_lane(mmltk::common::concurrency::WorkerPool& cpu_pool, std::vector<PredictionBufferLease>* capacity_slots) {
 if (!pending_lane_count() || encoding_full()) throw std::logic_error("no evaluation readback can enter matching");
 if (capacity_slots) {
  // Retain each readback through the last forward. The slots themselves
  // own the pending device tensors and lazily allocated keypoint buffers.
  capacity_slots->push_back(impl_->lane_futures_.front().get().lease);
  impl_->lane_futures_.pop_front();
  if (impl_->profile_) {
   impl_->lane_timing_.front().timing->accumulate(*impl_->profile_);
   impl_->timing_pool_->release(impl_->lane_timing_.front());
   impl_->lane_timing_.pop_front();
  }
  --impl_->progress_.in_flight_batches;
  return;
 }
 if (impl_->profile_) impl_->encoding_timing_.push_back(impl_->lane_timing_.front());
 try {
  auto staged = impl_->lane_futures_.front().get();
  enqueue_prediction_batch_matching(*impl_->matches_, cpu_pool, std::move(staged), impl_->profile_.get());
 } catch (...) {
  if (impl_->profile_) impl_->encoding_timing_.pop_back();
  throw;
 }
 impl_->lane_futures_.pop_front();
 if (impl_->profile_) impl_->lane_timing_.pop_front();
 impl_->update_profile_peaks();
}
std::size_t TrainingEvaluationRunOwner::drain_encoding() {
 const auto completed = impl_->matches_->reduce_oldest();
 if (impl_->profile_) {
  EvaluationCudaTimingLease& timing = impl_->encoding_timing_.front();
  timing.timing->accumulate(*impl_->profile_);
  impl_->timing_pool_->release(timing);
  impl_->encoding_timing_.pop_front();
 }
 impl_->progress_.completed_images += completed;
 if (impl_->progress_.in_flight_batches != 0U) --impl_->progress_.in_flight_batches;
 return completed;
}
EvalSummary TrainingEvaluationRunOwner::evaluate(const std::size_t max_dets_per_image, mmltk::common::concurrency::WorkerPool& cpu_pool, std::vector<EvaluationMetricDetail>* details) {
 const auto started = impl_->profile_ ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
 EvalSummary summary = dataset().evaluate(max_dets_per_image, cpu_pool, details ? EvaluationDetailRetention::Detailed : EvaluationDetailRetention::CompactOnly);
 if (details) *details = dataset().take_details();
 if (impl_->profile_) {
  const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started);
  impl_->profile_->final_sort_ap_nanoseconds.fetch_add(static_cast<std::uint64_t>(elapsed.count()), std::memory_order_relaxed);
  impl_->write_profile();
 }
 return summary;
}
void TrainingEvaluationRunOwner::settle(EvalSummary summary) {
 if (!impl_->lane_futures_.empty() || (impl_->matches_ && impl_->matches_->pending()) || !impl_->unsubmitted_timing_.empty() || !impl_->lane_timing_.empty() || !impl_->encoding_timing_.empty())
  throw std::logic_error("evaluation run cannot settle with outstanding work");
 if (impl_->terminal_) throw std::logic_error("evaluation run already reached a terminal outcome");
 impl_->terminal_ = EvaluationRunTerminal{std::move(summary), impl_->progress_.completed_images, impl_->dataset_->category_count(), impl_->progress_.cancelled};
 impl_->progress_.terminal = true;
}
PhaseTiming elapsed_timing(const std::chrono::steady_clock::time_point start, const std::size_t images) {
 const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
 return {
  seconds,
  seconds > 0.0 ? static_cast<double>(images) / seconds : 0.0,
  images,
 };
}
struct CapturedEvalSample {
 struct Rows {
  torch::Tensor boxes, labels, masks, keypoints;
  template <class Transform>
  void assign(const Rows& source, Transform&& transform) {
   template for (constexpr auto member : std::define_static_array(std::meta::nonstatic_data_members_of(^^Rows, std::meta::access_context::current()))) {
    if (source.[:member:].defined()) this->[:member:] = transform(source.[:member:]);
   }
  }
 };
 std::size_t lane = 0;
 torch::Tensor image, scores, indices;
 Rows raw, filtered;
 // Release whole-batch inputs as soon as the chosen row has finished copying.
 std::optional<PostprocessedBatch> copying;
};
namespace {
RuntimeConfig validation_runtime_config(const TrainRequest& options, const RuntimeContext& training) {
 auto config = training.config();
 config.lanes = options.validation_lanes;
 return config;
}
std::size_t validation_lane_capacity(const mmltk::backend::data::DatasetLoader* loader, const RuntimeSplit& split) {
 if (!loader) throw std::invalid_argument("training validation runtime requires a dataset loader");
 return std::min({std::max<std::size_t>(1, loader->num_batches()), static_cast<std::size_t>(split.lane_threads), mmltk::backend::ml::cuda::CudaEventPool::max_capacity - 1});
}
}  // namespace
struct TrainingValidationRuntime::Impl {
 struct ForwardLane final {
  std::shared_ptr<NativeRfDetrModel> model;
  std::unique_ptr<PostprocessLane> postprocess;
  torch::Tensor nested_mask, sample_pixels;
  std::unique_ptr<GpuBatchPreprocessor> preprocessor;
 };

public:
 Impl(const TrainRequest& options, RuntimeContext& runtime, std::unique_ptr<mmltk::backend::data::DatasetLoader> loader, size_t batch_size, const bool query_count_automatic)
     : runtime_(validation_runtime_config(options, runtime), ObjectiveWorkspaces::Omitted),
       loader_(std::move(loader)),
       batch_size_(std::max<size_t>(1, batch_size)),
       lane_pool_(validation_lane_capacity(loader_.get(), runtime_.split()), runtime_.lane_cpus(), "rfdtrnlane", 0U, &runtime_.execution().placement, false),
       query_count_automatic_(query_count_automatic) {}
 void initialize(const TrainRequest& options, EvaluationMetricSet metric_set, std::int64_t prediction_capacity) {
  metric_set = resolve_evaluation_metric_set(*loader_->compiled_source(), metric_set == EvaluationMetricSet::BBoxAndMask, metric_set == EvaluationMetricSet::BBoxAndKeypoint);
  detection_limit_ = resolve_dataset_limit(loader_->max_instances_per_image(), resolve_evaluation_max_dets(options.eval_max_dets));
  detection_limit_.automatic = options.eval_max_dets == 0;
  torch_cuda::TorchCudaDeviceGuard device_guard(torch_cuda::checked_device_index(options.device_id));
  inference_dtype_ = resolve_cuda_precision(options.precision, options.device_id);
  amp_enabled_ = inference_dtype_ != at::kFloat;
  const auto batch_capacity = checked_cast<std::int64_t>(batch_size_, "evaluation batch capacity exceeds int64_t");
  const auto batches = loader_->num_batches();
  const auto capacity = lane_pool_.size();
  facts_ = derive_training_validation_facts(options, 0);
  facts_.admitted_capacity = capacity;
  facts_.effective_batch_per_model = facts_.aggregate_round_images = checked_training_product(batch_size_, capacity);
  if (capacity < static_cast<std::size_t>(options.validation_lanes))
   facts_.limitation = capacity == std::max<std::size_t>(1, batches) ? ExecutionLimitation::SourceCapacity : ExecutionLimitation::BackendCapacity;
  compilation_mode_ = options.compilation_mode;
  pool_ = std::make_unique<InferenceLanes>(options.device_id, capacity);
  events_ = std::make_unique<TrainingEventOwner>(options.device_id, capacity);
  for (std::size_t index = 0; index < capacity; ++index) {
   forward_.push_back(std::make_unique<ForwardLane>());
   auto& lane = *forward_.back();
   torch_cuda::TorchCudaStreamGuard stream_guard(
    torch_cuda::getStreamFromExternal(reinterpret_cast<cudaStream_t>(pool_->stream(index).native_handle), torch_cuda::checked_device_index(options.device_id)));
   lane.nested_mask = torch::zeros({batch_capacity, loader_->image_height(), loader_->image_width()}, torch::TensorOptions().dtype(torch::kBool).device(torch_cuda::cuda_device(options.device_id)));
   lane.preprocessor = std::make_unique<GpuBatchPreprocessor>(batch_capacity, loader_->image_height(), loader_->image_width(), options.device_id, inference_dtype_);
  }
  evaluation_run_ = std::make_unique<TrainingEvaluationRunOwner>(EvaluationRunConfig{
   metric_set,
   batch_size_,
   checked_cast<std::size_t>(prediction_capacity, "negative evaluation prediction capacity"),
   capacity,
   batches,
   runtime_.cpu_pool().size(),
   checked_cast<std::uint32_t>(loader_->image_height(), "RF-DETR image height exceeds uint32_t"),
   checked_cast<std::uint32_t>(loader_->image_width(), "RF-DETR image width exceeds uint32_t"),
   options.device_id,
   options.validation_profile,
  });
  evaluation_run_->load_dataset(*loader_->compiled_source());
 }
 void begin_pass(bool capacity_only) {
  evaluation_run_->begin();
  if (!capacity_only) {
   loader_->begin_epoch();
   return;
  }
  // The readback pools follow the same round-robin lane order as submit.
  // Draw exactly one batch per admitted slot, including a short final batch
  // when the dataset itself bounds capacity. No prefetch survives the pass.
  std::size_t slots{};
  for (std::size_t i = 0; i < pool_->capacity(); ++i) slots += evaluation_run_->prediction_slot_capacity(i);
  const auto count = std::min<std::uint64_t>(loader_->num_images(), checked_training_product(batch_size_, slots));
  auto draws = std::make_shared<data::DatasetIndexSchedule>();
  draws->image_indices.reserve(count);
  for (auto slot : loader_->eligible_slots()) {
   if (draws->image_indices.size() == count) break;
   draws->image_indices.push_back(slot);
  }
  loader_->begin_epoch(std::move(draws));
 }
 torch::Tensor preprocess(const mmltk::backend::data::Batch& batch) { return forward_.at(active_)->preprocessor->run(batch, static_cast<int64_t>(batch_size_)); }
 void record_preprocess_consumer(cudaStream_t stream) { forward_.at(active_)->preprocessor->record_consumer(stream); }
 RuntimeContext& runtime() { return runtime_; }
 size_t batch_size() const { return batch_size_; }
 mmltk::backend::data::DatasetLoader& loader() { return *loader_; }
 bool amp_enabled() const noexcept { return amp_enabled_; }
 at::ScalarType inference_dtype() const noexcept { return inference_dtype_; }
 torch::Tensor nested_mask() const { return forward_.at(active_)->nested_mask; }
 mmltk::common::concurrency::WorkerPool& lane_pool() { return lane_pool_; }
 TrainingEvaluationRunOwner& evaluation_run() noexcept { return *evaluation_run_; }
 void settle_lanes() {
  const auto status = pool_ ? pool_->Drain() : mmltk::backend::ml::runtime::kRuntimeSuccess;
  if (status != mmltk::backend::ml::runtime::kRuntimeSuccess) throw mmltk::backend::ml::runtime::CudaOperationError(status, "training validation reader retirement");
  sample_.reset();
  for (auto& lane : forward_) lane->sample_pixels = torch::Tensor{};
 }
 const ResolvedDatasetLimit& detection_limit() const noexcept { return detection_limit_; }
 bool query_count_automatic() const noexcept { return query_count_automatic_; }

public:
 std::unique_ptr<InferenceLanes> pool_;
 RuntimeContext runtime_;
 std::unique_ptr<TrainingEventOwner> events_;
 std::vector<std::unique_ptr<ForwardLane>> forward_;
 std::size_t active_ = 0;
 const NativeRfDetrModel* source_ = nullptr;
 std::optional<std::uint64_t> version_;
 EvaluatedWeights weights_ = EvaluatedWeights::Ordinary;
 CompilationMode compilation_mode_ = CompilationMode::kNone;
 ExecutionFacts facts_;
 std::shared_ptr<mmltk::backend::data::DatasetLoader> loader_;
 std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner> checkout_retirement_ = std::make_shared<mmltk::frameworks::gpu::TerminalCudaRetirementOwner>(1U);
 size_t batch_size_ = 1;
 std::unique_ptr<TrainingEvaluationRunOwner> evaluation_run_;
 std::optional<CapturedEvalSample> sample_;
 EvaluationSampleWriter sample_writer_;
 mmltk::common::concurrency::WorkerPool lane_pool_;
 ResolvedDatasetLimit detection_limit_;
 at::ScalarType inference_dtype_ = at::kFloat;
 bool query_count_automatic_ = false;
 bool amp_enabled_ = false;
};
TrainingValidationRuntime::TrainingValidationRuntime(const TrainRequest& options, RuntimeContext& runtime, std::unique_ptr<mmltk::backend::data::DatasetLoader> loader, size_t batch_size,
 EvaluationMetricSet metric_set, const int64_t prediction_capacity, const bool query_count_automatic)
    : impl_(std::make_shared<Impl>(options, runtime, std::move(loader), batch_size, query_count_automatic)) {
 try {
  impl_->initialize(options, metric_set, prediction_capacity);
 } catch (...) {
  cancel();
  throw;
 }
}
TrainingValidationRuntime::~TrainingValidationRuntime() { cancel(); }
void TrainingValidationRuntime::cancel() noexcept {
 if (!impl_) return;
 try {
  impl_->sample_writer_.Flush();
 } catch (...) {}
 try {
  drain();
 } catch (const mmltk::backend::ml::runtime::CudaOperationError& error) {
  std::move(lease_).Install(mmltk::frameworks::gpu::TerminalCudaCustody::Share(std::move(impl_)), static_cast<cudaError_t>(error.status()));
 } catch (...) { std::move(lease_).Install(mmltk::frameworks::gpu::TerminalCudaCustody::Share(std::move(impl_)), cudaErrorUnknown); }
}
void TrainingValidationRuntime::drain() {
 if (!impl_) throw std::runtime_error("training validation has terminal CUDA custody");
 if (impl_->evaluation_run_) impl_->evaluation_run_->cancel();
 impl_->settle_lanes();
}
std::size_t TrainingValidationRuntime::admitted_images() const noexcept { return std::min(impl_->evaluation_run_->dataset().image_count(), impl_->loader_->admitted_images()); }
std::size_t TrainingValidationRuntime::lane_capacity() const noexcept { return impl_->pool_->capacity(); }
ExecutionFacts TrainingValidationRuntime::execution_facts() const { return impl_->facts_; }
std::size_t TrainingValidationRuntime::admit_lane() { return impl_->active_ = impl_->pool_->Admit(); }
std::uintptr_t TrainingValidationRuntime::active_stream() const { return impl_->pool_->stream(impl_->active_).native_handle; }
NativeRfDetrModel& TrainingValidationRuntime::active_model() { return *impl_->forward_.at(impl_->active_)->model; }
PostprocessLane& TrainingValidationRuntime::active_postprocess() { return *impl_->forward_.at(impl_->active_)->postprocess; }
TrainingEventOwner& TrainingValidationRuntime::events() { return *impl_->events_; }
void TrainingValidationRuntime::submitted() { impl_->pool_->Submitted(impl_->active_); }
void TrainingValidationRuntime::release_oldest() {
 const auto lane = impl_->pool_->WaitOldest();
 impl_->pool_->ReleaseOldest();
 if (impl_->sample_ && impl_->sample_->lane == lane) impl_->sample_->copying.reset();
 impl_->forward_[lane]->sample_pixels = torch::Tensor{};
}
void TrainingValidationRuntime::bind_model(const NativeRfDetrModel& model, std::optional<std::uint64_t> version, EvaluatedWeights weights) {
 drain();
 if (version && impl_->source_ == &model && impl_->version_ == version && impl_->weights_ == weights) return;
 impl_->source_ = nullptr;
 impl_->version_.reset();
 const auto producer = torch_cuda::getCurrentCUDAStream(torch_cuda::checked_device_index(impl_->runtime_.execution().device));
 // The one mutable-master copy stays on its producer stream. Even a failed
 // snapshot remains ordered before an unwinding EMA restore on that stream.
 impl_->forward_.front()->model = model.make_inference_clone(static_cast<std::int32_t>(impl_->batch_size_), impl_->compilation_mode_);
 impl_->pool_->WaitSource(0, {reinterpret_cast<std::uintptr_t>(producer.stream()), true});
 for (std::size_t index = 0; index < impl_->forward_.size(); ++index) {
  auto& lane = *impl_->forward_[index];
  const auto stream = impl_->pool_->stream(index);
  torch_cuda::TorchCudaStreamGuard stream_guard(
   torch_cuda::getStreamFromExternal(reinterpret_cast<cudaStream_t>(stream.native_handle), torch_cuda::checked_device_index(impl_->runtime_.execution().device)));
  if (index != 0) lane.model = impl_->forward_.front()->model->make_inference_clone(static_cast<std::int32_t>(impl_->batch_size_), impl_->compilation_mode_);
  lane.postprocess = std::make_unique<PostprocessLane>(lane.model->class_layout());
  lane.postprocess->Prepare(lane.model->parameters().front().device());
  impl_->pool_->ReleaseSource(index);
 }
 impl_->source_ = &model;
 impl_->version_ = version;
 impl_->weights_ = weights;
}
void TrainingValidationRuntime::begin_pass(bool capacity_only) { impl_->begin_pass(capacity_only); }
torch::Tensor TrainingValidationRuntime::preprocess(const mmltk::backend::data::Batch& batch) { return impl_->preprocess(batch); }
void TrainingValidationRuntime::record_preprocess_consumer(cudaStream_t stream) { impl_->record_preprocess_consumer(stream); }
RuntimeContext& TrainingValidationRuntime::runtime() { return impl_->runtime(); }
size_t TrainingValidationRuntime::batch_size() const { return impl_->batch_size(); }
mmltk::backend::data::DatasetLoader& TrainingValidationRuntime::loader() { return impl_->loader(); }
DatasetBatchLease TrainingValidationRuntime::loader_checkout() { return {impl_->loader_, impl_->checkout_retirement_}; }
bool TrainingValidationRuntime::amp_enabled() const noexcept { return impl_->amp_enabled(); }
at::ScalarType TrainingValidationRuntime::inference_dtype() const noexcept { return impl_->inference_dtype(); }
torch::Tensor TrainingValidationRuntime::nested_mask() const { return impl_->nested_mask(); }
mmltk::common::concurrency::WorkerPool& TrainingValidationRuntime::lane_pool() { return impl_->lane_pool(); }
TrainingEvaluationRunOwner& TrainingValidationRuntime::evaluation_run() noexcept { return impl_->evaluation_run(); }
void TrainingValidationRuntime::sample_pixels(const mmltk::backend::data::Batch& batch, std::int64_t row) {
 auto& p = *impl_;
 if (batch.ranges) {
  if (row < 0 || static_cast<std::size_t>(row) >= batch.num_images) throw std::out_of_range("retained evaluation row");
  auto& output = p.forward_[p.active_]->sample_pixels;
  const auto device = p.runtime_.execution().device;
  output = torch::empty({3, p.loader_->image_height(), p.loader_->image_width()}, torch::TensorOptions().dtype(torch::kFloat32).device(mmltk::backend::ml::cuda::cuda_device(device)));
  const auto stream = mmltk::backend::ml::cuda::current_torch_cuda_stream_object(mmltk::backend::ml::cuda::checked_device_index(device)).stream();
  batch.ranges->images({batch.image_indices + row, 1}, stream,
   [&](std::size_t, const data::CompiledSlice& image) { data::CompiledSourceReader::copy_output(image, {output.data_ptr<float>(), p.loader_->image_stride() / sizeof(float)}, stream); }, batch.stop);
  return;
 }
 p.forward_[p.active_]->sample_pixels = make_device_batch_tensor(batch, p.runtime_.execution().device, p.loader_->image_height(), p.loader_->image_width()).select(0, row).clone();
}
void TrainingValidationRuntime::sample_outputs(const PostprocessedBatch& output, std::int64_t row) {
 auto& p = *impl_;
 if (p.sample_ && p.sample_->copying) {
  // A new reservoir winner can arrive before the preceding lane is drained.
  // Finish its outstanding row copy before replacing the one retained image.
  const auto previous = p.pool_->stream(p.sample_->lane);
  mmltk::frameworks::gpu::ensure_cuda_ok(cudaStreamSynchronize(reinterpret_cast<cudaStream_t>(previous.native_handle)), "retire superseded sample row");
 }
 auto& sample = p.sample_.emplace();
 sample.lane = p.active_;
 sample.image = std::move(p.forward_[p.active_]->sample_pixels);
 sample.copying = output;
 const auto retain = [row](const torch::Tensor& tensor) {
  auto image = tensor.select(0, row);
  return tensor.size(0) == 1 ? image : image.clone();
 };
 sample.scores = retain(output.scores);
 sample.raw.assign({output.boxes, output.labels, output.masks.value_or(torch::Tensor{}), output.keypoints.value_or(torch::Tensor{})}, retain);
}
void TrainingValidationRuntime::draw_sample(const RenderSampleOptions& options) {
 auto& p = *impl_;
 if (!p.sample_) return;
 auto& sample = *p.sample_;
 const auto stream = reinterpret_cast<cudaStream_t>(p.pool_->stream(sample.lane).native_handle);
 torch_cuda::TorchCudaStreamGuard producer(torch_cuda::getStreamFromExternal(stream, torch_cuda::checked_device_index(p.runtime_.execution().device)));
 sample.indices = sample.scores.gt(0.35F).logical_and(sample.raw.labels.ge(0)).nonzero().squeeze(1);
 sample.filtered.assign(sample.raw, [&](const torch::Tensor& tensor) { return tensor.index_select(0, sample.indices); });
 mmltk::frameworks::gpu::ensure_cuda_ok(settle_filter_(stream), "settle selected evaluation sample");
 p.sample_writer_.Draw(sample.image, sample.filtered.boxes, sample.filtered.labels, sample.filtered.masks, options, &sample.filtered.keypoints);
 p.sample_.reset();
}
void TrainingValidationRuntime::finish_pass(EvalSummary summary) {
 impl_->sample_writer_.Flush();
 impl_->settle_lanes();
 impl_->evaluation_run_->settle(std::move(summary));
}
std::size_t TrainingValidationRuntime::detection_limit() const noexcept { return impl_->detection_limit().as_size; }
bool TrainingValidationRuntime::automatic_detection_limit() const noexcept { return impl_->detection_limit().automatic; }
bool TrainingValidationRuntime::query_count_automatic() const noexcept { return impl_->query_count_automatic(); }
EvalPassResult evaluate_model(const TrainRequest& options, TrainingValidationRuntime& validation, NativeRfDetrModel& model, EvaluationPurpose purpose, EvaluatedWeights evaluated_weights,
 std::optional<int> current_epoch, std::optional<std::uint64_t> parameter_version, const std::function<void(const PhaseTiming&, std::size_t)>& report_progress, bool capacity_only) {
 const bool capture_eval_sample = purpose == EvaluationPurpose::ScheduledValidation;
 if (capture_eval_sample && !current_epoch) throw std::logic_error("scheduled validation requires its epoch");
 mmltk::common::logging::ScopedProfile profile_rfdetr_train_eval_total{"rfdetr.train.eval.total"};
 RuntimeContext& runtime = validation.runtime();
 auto& event_owner = validation.events();
 ScopedRuntimeContext evaluation_context(&runtime);
 mmltk::backend::data::DatasetLoader& loader = validation.loader();
 EvalPassResult result;
 c10::InferenceMode inference_mode;
 struct RestoreMode final {
  NativeRfDetrModel& module;
  bool training;
  ~RestoreMode() { module.train(training); }
 } restore_mode{(model), (model).is_training()};
 model.eval();
 auto cancel_unsettled_run = std::unique_ptr<TrainingValidationRuntime, void (*)(TrainingValidationRuntime*)>{&validation, [](TrainingValidationRuntime* owner) { owner->cancel(); }};
 validation.bind_model(model, parameter_version, evaluated_weights);
 validation.begin_pass(capacity_only);
 TrainingEvaluationRunOwner& evaluation_run = validation.evaluation_run();
 const bool amp_enabled = validation.amp_enabled();
 const at::ScalarType autocast_dtype = validation.inference_dtype();
 const auto metric_set = evaluation_run.dataset().facts().metric_set;
 const bool metric_masks = metric_set == EvaluationMetricSet::BBoxAndMask;
 const auto started_at = std::chrono::steady_clock::now();
 const bool profiling = evaluation_run.profiling();
 if (profiling) {
  evaluation_run.configure_profile(EvaluationProfileSetup{
   options.output_dir / "validation_profile.jsonl",
   "training_validation",
   purpose == EvaluationPurpose::FinalTest ? "test" : (evaluated_weights == EvaluatedWeights::Ema ? "ema" : "model"),
   evaluation_precision_name(autocast_dtype),
   current_epoch.has_value() ? std::optional<int>(*current_epoch + 1) : std::nullopt,
   evaluation_run.dataset().facts().metric_set,
   validation.batch_size(),
   loader.image_height(),
   loader.image_width(),
   static_cast<size_t>(model.config().num_queries),
   loader.max_instances_per_image(),
   validation.detection_limit(),
   static_cast<size_t>(model.config().num_classes),
   validation.query_count_automatic(),
   validation.automatic_detection_limit(),
   started_at,
  });
 }
 // Each receipt covers one admitted batch, independently of forward and matching capacities.
 const auto total_images = validation.admitted_images();
 const auto total_batches = loader.num_batches();
 if (report_progress) report_progress({}, 0);
 size_t seen_images = 0;
 std::unique_ptr<spdmon::ProgressBar> progress;
 if (options.progress_bar) {
  auto label = purpose == EvaluationPurpose::FinalTest             ? std::string("test")
               : purpose == EvaluationPurpose::SelectionValidation ? std::string("selection validation")
                                                                   : std::format("{} {}/{}", evaluated_weights == EvaluatedWeights::Ema ? "ema" : "val", *current_epoch + 1, options.epochs);
  progress = std::make_unique<spdmon::ProgressBar>(std::move(label), total_images, "img");
 }
 std::mt19937_64 sample_rng(static_cast<uint64_t>(options.seed) ^ (current_epoch.has_value() ? (0x9e3779b97f4a7c15ULL + static_cast<uint64_t>(*current_epoch + 1)) : 0xd1b54a32d192ed03ULL));
 mmltk::common::concurrency::WorkerPool& lane_pool = validation.lane_pool();
 mmltk::common::concurrency::WorkerPool& cpu_pool = runtime.cpu_pool();
 torch_cuda::TorchCudaDeviceGuard device_guard(torch_cuda::checked_device_index(options.device_id));
 auto drain_cpu = [&]() {
  const size_t completed_count = evaluation_run.drain_encoding();
  if (progress) { progress->add(completed_count); }
  if (report_progress) {
   const auto reduced = evaluation_run.progress();
   const auto completed_batches = reduced.submitted_batches - reduced.in_flight_batches;
   if (completed_batches < total_batches) report_progress(elapsed_timing(started_at, reduced.completed_images), completed_batches);
  }
 };
 std::vector<PredictionBufferLease> capacity_slots;
 if (capacity_only) capacity_slots.reserve(total_batches);
 const auto release_forward = [&] {
  if (evaluation_run.encoding_full()) drain_cpu();
  evaluation_run.drain_lane(cpu_pool, capacity_only ? &capacity_slots : nullptr);
  // The readback stream has its dependency and owns its source tensors.
  // Settle only the producer's scratch; CPU readers retain their own slot.
  validation.release_oldest();
 };
 mmltk::backend::data::Batch batch{};
 while (true) {
  if (evaluation_run.pending_lane_count() == validation.lane_capacity()) release_forward();
  auto batch_guard = validation.loader_checkout();
  if (!loader.next_batch(batch)) break;
  batch_guard.Adopt(batch);
  const auto lane_index = validation.admit_lane();
  ScopedRuntimeContext lane_context(&runtime, lane_index);
  const auto forward_stream = validation.active_stream();
  torch_cuda::TorchCudaStreamGuard forward_guard(torch_cuda::getStreamFromExternal(reinterpret_cast<cudaStream_t>(forward_stream), torch_cuda::checked_device_index(options.device_id)));
  auto& forward_model = validation.active_model();
  auto& evaluation_postprocess = validation.active_postprocess();
  mmltk::common::logging::ScopedProfile profile_rfdetr_train_eval_batch{"rfdetr.train.eval.batch"};
  {
   mmltk::common::logging::ScopedProfile profile_rfdetr_train_eval_wait_batch{"rfdetr.train.eval.wait_batch"};
   if (profiling) {
    const auto phase_started = std::chrono::steady_clock::now();
    loader.wait_batch(batch);
    evaluation_run.record_loader_wait(std::chrono::duration<double>(std::chrono::steady_clock::now() - phase_started).count());
   }
  }
  batch_guard.Handoff(forward_stream);
  mmltk::common::logging::profile_add_value("rfdetr.train.eval.images", batch.num_images);
  EvaluationCudaTimingLease batch_timing;
  cudaStream_t evaluation_stream = nullptr;
  if (profiling) {
   batch_timing = evaluation_run.acquire_timing();
   evaluation_stream = torch_cuda::current_torch_cuda_stream_object(torch_cuda::checked_device_index(options.device_id)).stream();
   evaluation_run.record_timing_start(batch_timing, EvaluationCudaBatchTiming::Phase::Preprocessing, evaluation_stream);
  }
  torch::Tensor inference_input;
  {
   mmltk::common::logging::ScopedProfile profile_rfdetr_train_eval_normalize{"rfdetr.train.eval.normalize"};
   inference_input = validation.preprocess(batch);
  }
  if (batch_timing) { evaluation_run.record_timing_stop(batch_timing, EvaluationCudaBatchTiming::Phase::Preprocessing, evaluation_stream); }
  std::optional<size_t> sampled_image_pos;
  if (capture_eval_sample) {
   for (size_t image_pos = 0; image_pos < batch.num_images; ++image_pos) {
    ++seen_images;
    std::uniform_int_distribution<size_t> select_current(0, seen_images - 1);
    if (select_current(sample_rng) == 0) sampled_image_pos = image_pos;
   }
  }
  if (sampled_image_pos) validation.sample_pixels(batch, static_cast<int64_t>(*sampled_image_pos));
  auto prediction_slot = evaluation_run.acquire_next_prediction_slot();
  auto& prediction_metadata = prediction_slot.buffers->images;
  prepare_prediction_batch_metadata(prediction_metadata, batch);
  batch_guard.Release();
  const bool request_masks = model.config().has_masks() && (metric_masks || sampled_image_pos.has_value());
  ModelOutputs outputs;
  {
   mmltk::common::logging::ScopedProfile profile_rfdetr_train_eval_forward{"rfdetr.train.eval.forward"};
   if (batch_timing) { evaluation_run.record_timing_start(batch_timing, EvaluationCudaBatchTiming::Phase::ModelForward, evaluation_stream); }
   {
    mmltk::backend::ml::cuda::TorchAutocastScope autocast_guard(amp_enabled, autocast_dtype);
    outputs = forward_model.forward({inference_input, validation.nested_mask()}, request_masks, ModelOutputSelection::Final);
   }
   assert_inference_output_dtype(outputs.main, autocast_dtype, "RF-DETR training validation");
   validation.record_preprocess_consumer(torch_cuda::current_torch_cuda_stream_object(torch_cuda::checked_device_index(options.device_id)).stream());
   if (profiling) {
    evaluation_run.record_model_output(evaluation_precision_name(outputs.main.pred_logits.scalar_type()), evaluation_precision_name(outputs.main.pred_boxes.scalar_type()),
     static_cast<size_t>(outputs.main.pred_logits.size(1)), static_cast<size_t>(outputs.main.pred_logits.size(2)));
   }
   if (batch_timing) { evaluation_run.record_timing_stop(batch_timing, EvaluationCudaBatchTiming::Phase::ModelForward, evaluation_stream); }
  }
  const auto real_count = static_cast<int64_t>(batch.num_images);
  const auto physical_count = outputs.main.pred_logits.size(0);
  if (physical_count < real_count) { throw std::runtime_error("RF-DETR validation output batch is smaller than the input batch"); }
  const auto slice = physical_count > real_count ? std::optional{RfdetrOutputProjection::BatchSlice{0, real_count}} : std::nullopt;
  const auto tensors = RfdetrOutputProjection::batch_view(outputs.main, slice, request_masks, model.config().keypoints_per_class);
  PostprocessedBatch processed = [&]() {
   mmltk::common::logging::ScopedProfile profile_rfdetr_train_eval_postprocess{"rfdetr.train.eval.postprocess"};
   if (batch_timing) { evaluation_run.record_timing_start(batch_timing, EvaluationCudaBatchTiming::Phase::Postprocess, evaluation_stream); }
   PostprocessedBatch postprocessed =
    postprocess_output_batch_fixed_size(tensors, static_cast<int64_t>(loader.image_height()), static_cast<int64_t>(loader.image_width()), model.config().num_select, &evaluation_postprocess);
   for (std::size_t image = 0; image < batch.num_images; ++image) {
    const auto geometry = loader.geometry(static_cast<std::uint32_t>(prediction_metadata[image].dataset_index));
    clip_prediction_boxes_(postprocessed.boxes[image], geometry.offset_x, geometry.offset_y, geometry.offset_x + geometry.resized_width, geometry.offset_y + geometry.resized_height);
   }
   if (batch_timing) { evaluation_run.record_timing_stop(batch_timing, EvaluationCudaBatchTiming::Phase::Postprocess, evaluation_stream); }
   return postprocessed;
  }();
  auto processed_ready = record_current_stream_event(event_owner.pool(), options.device_id, "record train eval prediction readiness");
  if (!processed_ready.has_value()) { throw std::runtime_error("training event pool is unavailable for evaluation"); }
  const size_t processed_count = std::min(static_cast<size_t>(processed.size()), static_cast<size_t>(batch.num_images));
  prediction_metadata.resize(processed_count);
  if (sampled_image_pos && *sampled_image_pos < processed_count) validation.sample_outputs(processed, static_cast<int64_t>(*sampled_image_pos));
  if (!metric_masks) processed.masks.reset();
  if (metric_set != EvaluationMetricSet::BBoxAndKeypoint) processed.keypoints.reset();
  evaluation_run.submit(lane_pool,
   [processed = std::move(processed), processed_ready = std::move(*processed_ready), lease = std::move(prediction_slot), category_count = loader.num_classes(), max_dets = validation.detection_limit(),
    device_id = options.device_id, catalog = model.class_layout()->catalog()](auto& lane) mutable {
   processed_ready.wait(reinterpret_cast<std::uintptr_t>(lane.stream.stream()), "wait for train eval prediction readiness");
   processed_ready.retire();
   c10::InferenceMode lane_inference_mode;
   torch_cuda::TorchCudaDeviceGuard lane_device_guard(torch_cuda::checked_device_index(device_id));
   torch_cuda::TorchCudaStreamGuard stream_guard(lane.stream);
   return stage_prediction_batch(std::move(processed), category_count, max_dets, std::move(lease), device_id, reinterpret_cast<void*>(lane.stream.stream()), std::move(catalog));
  },
   batch_timing);
  validation.submitted();
 }
 while (evaluation_run.pending_lane_count() != 0U) release_forward();
 while (evaluation_run.pending_encoding_count() != 0U) { drain_cpu(); }
 if (capacity_only) {
  // The warmed clones, preprocessors and postprocessors remain resident.
  // Explicitly propagate retirement errors before reusing the owner.
  for (const auto& slot : capacity_slots) mmltk::frameworks::gpu::ensure_cuda_ok(slot.buffers->wait_for_readback(), "settle validation capacity readback");
  capacity_slots.clear();
  validation.drain();
  loader.synchronize();
  static_cast<void>(cancel_unsettled_run.release());
  return result;
 }
 const auto reduced = evaluation_run.progress();
 if (reduced.completed_images != total_images || reduced.submitted_batches != total_batches || reduced.in_flight_batches != 0)
  throw std::runtime_error("evaluation matched counts differ from the admitted pass");
 if (capture_eval_sample) {
  RenderSampleOptions render_options;
  render_options.num_classes = static_cast<int>(model.class_layout()->catalog()->size());
  render_options.output_path = options.output_dir / "eval_samples" / std::format("epoch_{}.png", *current_epoch + 1);
  render_options.class_catalog = model.class_layout()->catalog();
  validation.draw_sample(render_options);
 }
 {
  mmltk::common::logging::ScopedProfile profile_rfdetr_train_eval_metric{"rfdetr.train.eval.metric"};
  result.summary = evaluation_run.evaluate(validation.detection_limit(), cpu_pool, validation.held_out);
  result.summary.model_detection_budget = checked_cast<std::uint32_t>(model.config().num_select, "training model detection budget exceeds uint32_t");
 }
 validation.finish_pass(result.summary);
 static_cast<void>(cancel_unsettled_run.release());
 result.timing = elapsed_timing(started_at, reduced.completed_images);
 if (report_progress) report_progress(result.timing, reduced.submitted_batches);
 if (progress) progress->close();
 return result;
}
}  // namespace mmltk::backend::models::rfdetr
