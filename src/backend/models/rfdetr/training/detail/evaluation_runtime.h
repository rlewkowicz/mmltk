#pragma once
#include "src/backend/data/loading/dataset_loader.h"
#include "src/backend/models/rfdetr/contract/training_metrics.h"
#include "src/backend/models/rfdetr/contract/workflow_requests.h"
#include "src/backend/models/rfdetr/core/evaluation.h"
#include "src/backend/models/rfdetr/core/model_fwd.h"
#include "src/backend/models/rfdetr/core/runtime.h"
#include "src/frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include <array>
#include <span>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include <cuda_runtime.h>
#include <torch/types.h>
#include "src/backend/ml/cuda/torch_cuda_utils.h"
#include "src/backend/models/rfdetr/core/postprocess.h"
#include "src/backend/models/rfdetr/core/evaluator.h"
#include "src/backend/models/rfdetr/core/dataset_batch_lease.h"
#include "src/common/concurrency/worker_pool.h"
namespace mmltk::backend::models::rfdetr {
struct RenderSampleOptions;
namespace testsupport {
struct EvaluationSampleTestAccess;
}
class TrainingEventOwner;
struct PredictionBatchMetadata {
 std::int64_t dataset_index = 0;
 std::int64_t image_id = 0;
};
void prepare_prediction_batch_metadata(std::vector<PredictionBatchMetadata>& metadata, const mmltk::backend::data::Batch& batch);
struct EvaluationRunConfig final {
 EvaluationMetricSet metric_set = EvaluationMetricSet::BBox;
 std::size_t batch_capacity = 1U;
 std::size_t prediction_capacity = 1U;
 std::size_t lane_count = 1U;
 std::size_t admitted_batches = 1U;
 std::size_t matching_workers = 1U;
 std::uint32_t image_height = 0U;
 std::uint32_t image_width = 0U;
 int device_id = 0;
 bool profile = false;
};
struct EvaluationRunProgress final {
 std::size_t submitted_batches = 0U;
 std::size_t completed_images = 0U;
 std::size_t in_flight_batches = 0U;
 bool cancelled = false;
 bool terminal = false;
};
struct EvaluationRunTerminal final {
 EvalSummary summary{};
 std::size_t image_count = 0U;
 std::size_t category_count = 0U;
 bool cancelled = false;
};
struct EvaluationProfileSetup {
 std::filesystem::path jsonl_path;
 std::string event_source;
 std::string model_source;
 std::string expected_precision;
 std::optional<int> validation_pass;
 EvaluationMetricSet metric_set = EvaluationMetricSet::BBox;
 size_t batch_size = 0;
 size_t image_height = 0;
 size_t image_width = 0;
 size_t query_count = 0;
 size_t persisted_max_instances_per_image = 0;
 size_t resolved_detection_cap = 0;
 size_t class_count = 0;
 bool query_count_automatic = false;
 bool detection_cap_automatic = false;
 std::chrono::steady_clock::time_point started_at = std::chrono::steady_clock::now();
};
struct EvaluationProfileRecord final : EvaluationProfileSetup {
 std::string precision;
 std::string box_precision;
 bool sdp_flash_enabled = false;
 bool sdp_mem_efficient_enabled = false;
 bool sdp_math_enabled = false;
 bool sdp_cudnn_enabled = false;
 size_t resolved_query_count = 0;
 size_t backend_query_count = 0;
 size_t transferred_bytes = 0;
 size_t mask_transferred_bytes = 0;
 size_t peak_in_flight_tasks = 0;
 size_t peak_in_flight_slots = 0;
 double loader_wait_seconds = 0.0;
 double preprocessing_seconds = 0.0;
 double model_forward_seconds = 0.0;
 double postprocess_seconds = 0.0;
 std::atomic<uint64_t> d2h_wait_nanoseconds{0};
 std::atomic<uint64_t> cpu_encode_nanoseconds{0};
 std::atomic<uint64_t> cpu_match_nanoseconds{0};
 std::atomic<uint64_t> final_sort_ap_nanoseconds{0};
 std::atomic<size_t> iou_candidate_count{0};
 std::atomic<size_t> mask_iou_candidate_count{0};
 std::atomic<size_t> mask_task_count{0};
};
void capture_sdp_backend_flags(EvaluationProfileRecord& profile);
const char* evaluation_precision_name(at::ScalarType scalar_type) noexcept;
class EvaluationCudaBatchTiming final {
public:
 enum class Phase : std::uint8_t {
  Preprocessing = 0,
  ModelForward = 1,
  Postprocess = 2,
 };
 EvaluationCudaBatchTiming();
 ~EvaluationCudaBatchTiming();
 EvaluationCudaBatchTiming(const EvaluationCudaBatchTiming&) = delete;
 EvaluationCudaBatchTiming& operator=(const EvaluationCudaBatchTiming&) = delete;
 void record_start(Phase phase, cudaStream_t stream);
 void record_stop(Phase phase, cudaStream_t stream);
 void accumulate(EvaluationProfileRecord& profile) const;

private:
 static constexpr size_t event_index(const Phase phase, const bool stop) { return static_cast<size_t>(phase) * 2U + static_cast<size_t>(stop); }
 double elapsed_seconds(Phase phase) const;
 void destroy_events() noexcept;
 std::array<cudaEvent_t, 6> events_{};
};
struct EvaluationCudaTimingLease {
 EvaluationCudaBatchTiming* timing = nullptr;
 size_t slot_index = 0;
 explicit inline operator bool() const noexcept { return timing != nullptr; }
};
class EvaluationCudaTimingPool final {
public:
 explicit EvaluationCudaTimingPool(size_t slot_count);
 EvaluationCudaTimingLease acquire();
 void release(EvaluationCudaTimingLease& lease);

private:
 std::vector<std::unique_ptr<EvaluationCudaBatchTiming>> slots_;
 std::vector<size_t> free_slots_;
};
using CompactImageMatchRecord = EvaluationDatasetOwner::MatchRecord;
using ImageEvaluationMatches = EvaluationDatasetOwner::ImageMatches;
struct PinnedBBoxPredictionBuffers {
 torch::Tensor scores_cpu;
 torch::Tensor labels_cpu;
 torch::Tensor boxes_cpu;
 torch::Tensor counts_cpu;
 int64_t batch_capacity = 0;
 int64_t prediction_capacity = 0;
 void ensure_capacity(int64_t batch_count, int64_t prediction_count);
};
struct PinnedMaskPredictionBuffers {
 torch::Tensor masks_cpu;
 torch::Tensor masks_gpu;
 uint32_t mask_height = 0;
 uint32_t mask_width = 0;
 int64_t packed_mask_bytes = 0;
 void ensure_capacity(int64_t batch_count, int64_t prediction_count, int64_t batch_capacity, int64_t prediction_capacity, uint32_t height, uint32_t width, int device_id);
};
enum class PredictionSlotState : std::uint8_t {
 Free,
 GpuFilling,
 D2HPending,
 CpuMatching,
};
struct PredictionSettlement {
 decltype(&cudaEventSynchronize) event = &cudaEventSynchronize;
 decltype(&cudaStreamSynchronize) stream = &cudaStreamSynchronize;
};
struct PinnedPredictionBuffers {
 std::vector<PredictionBatchMetadata> images;
 PinnedBBoxPredictionBuffers bbox;
 torch::Tensor keypoint_xy_gpu, keypoint_xy_cpu;
 std::optional<PinnedMaskPredictionBuffers> mask;
 cudaEvent_t ready_event = nullptr;
 int event_device_id = -1;
 std::atomic<PredictionSlotState> state{PredictionSlotState::Free};
 std::mutex consume_mutex;
 PostprocessedBatch pending_gpu;
 PredictionSettlement settlement;
 cudaError_t settlement_failure = cudaSuccess;
 cudaError_t wait_for_readback() noexcept;
 void settle_copy(cudaStream_t partial_stream) noexcept;
 bool allow_mask_reconfiguration = false;
 ~PinnedPredictionBuffers();
 void ensure_ready_event(int device_id);
 torch::Tensor stage_keypoint_xy(const torch::Tensor& source, std::int64_t batch_count, std::int64_t prediction_count);
 void transition(PredictionSlotState expected, PredictionSlotState next, const char* operation);
};
struct PredictionBufferLease {
 std::shared_ptr<PinnedPredictionBuffers> buffers;
 std::shared_ptr<void> release_guard;
};
struct PredictionBufferConfig {
 int64_t batch_capacity = 0;
 int64_t prediction_capacity = 0;
 std::optional<std::pair<uint32_t, uint32_t>> mask_shape;
 int device_id = -1;
 bool allow_mask_reconfiguration = false;
 PredictionSettlement settlement{};
};
class PredictionBufferSlotPool final : public std::enable_shared_from_this<PredictionBufferSlotPool> {
public:
 PredictionBufferSlotPool(size_t slot_count, const PredictionBufferConfig& config);
 PredictionBufferLease acquire();
 [[nodiscard]] std::size_t capacity() const noexcept { return slots_.size(); }

private:
 void release(size_t slot_index) noexcept;
 mmltk::frameworks::gpu::TerminalCudaRetirementOwner retirement_{1};
 mmltk::frameworks::gpu::TerminalCudaRetirementLease terminal_ = mmltk::frameworks::gpu::ReserveTerminalCudaLease(retirement_);
 std::mutex mutex_;
 std::condition_variable cv_;
 std::vector<std::shared_ptr<PinnedPredictionBuffers>> slots_;
 std::vector<size_t> free_slots_;
};
struct StagedBBoxPredictionBatch {
 torch::Tensor scores_cpu;
 torch::Tensor labels_cpu;
 torch::Tensor boxes_cpu;
 torch::Tensor counts_cpu;
};
struct StagedMaskPredictionBatch {
 torch::Tensor masks_cpu;
 uint32_t height = 0;
 uint32_t width = 0;
};
struct StagedPredictionBatch {
 std::span<PredictionBatchMetadata> images;
 StagedBBoxPredictionBatch bbox;
 std::optional<StagedMaskPredictionBatch> mask;
 size_t max_dets_per_image = 0;
 PredictionBufferLease lease;
 std::optional<torch::Tensor> keypoint_xy_cpu;
};
struct EvaluationPredictionLane {
 mmltk::backend::ml::cuda::TorchCudaStream stream;
 std::shared_ptr<PredictionBufferSlotPool> slot_pool;
};
using EvaluationLaneWork = std::move_only_function<StagedPredictionBatch(EvaluationPredictionLane&)>;
StagedPredictionBatch stage_prediction_batch(PostprocessedBatch batch, size_t category_count, size_t max_dets_per_image, PredictionBufferLease lease, int device_id, void* stream_handle,
 std::shared_ptr<const mmltk::backend::data::catalog::ClassCatalog> catalog = {});
void enqueue_prediction_batch_matching(EvaluationMatchQueue&, mmltk::common::concurrency::WorkerPool&, StagedPredictionBatch&&, EvaluationProfileRecord*);
class TrainingEvaluationRunOwner final {
public:
 explicit TrainingEvaluationRunOwner(EvaluationRunConfig config);
 ~TrainingEvaluationRunOwner();
 TrainingEvaluationRunOwner(TrainingEvaluationRunOwner&&) noexcept;
 TrainingEvaluationRunOwner& operator=(TrainingEvaluationRunOwner&&) noexcept;
 TrainingEvaluationRunOwner(const TrainingEvaluationRunOwner&) = delete;
 TrainingEvaluationRunOwner& operator=(const TrainingEvaluationRunOwner&) = delete;
 void begin();
 void cancel() noexcept;
 [[nodiscard]] EvaluationRunProgress progress() const noexcept;
 [[nodiscard]] std::optional<EvaluationRunTerminal> terminal() const;
 void load_dataset(const mmltk::backend::data::CompiledDataset& source);
 [[nodiscard]] EvaluationDatasetOwner& dataset() noexcept;
 [[nodiscard]] const EvaluationDatasetOwner& dataset() const noexcept;
 [[nodiscard]] std::size_t pending_lane_count() const noexcept;
 [[nodiscard]] std::size_t pending_encoding_count() const noexcept;
 [[nodiscard]] std::size_t prediction_slot_capacity(std::size_t lane) const;
 [[nodiscard]] std::size_t encoding_capacity() const noexcept;
 [[nodiscard]] bool encoding_full() const noexcept;
 [[nodiscard]] bool profiling() const noexcept;
 void configure_profile(EvaluationProfileSetup setup);
 void record_loader_wait(double seconds) noexcept;
 void record_timing_start(EvaluationCudaTimingLease lease, EvaluationCudaBatchTiming::Phase phase, void* stream);
 void record_timing_stop(EvaluationCudaTimingLease lease, EvaluationCudaBatchTiming::Phase phase, void* stream);
 void record_model_output(std::string precision, std::string box_precision, std::size_t query_count, std::size_t class_count);
 [[nodiscard]] EvaluationCudaTimingLease acquire_timing();
 [[nodiscard]] PredictionBufferLease acquire_next_prediction_slot();
 void submit(mmltk::common::concurrency::WorkerPool& lane_pool, EvaluationLaneWork work, EvaluationCudaTimingLease timing);
 void drain_lane(mmltk::common::concurrency::WorkerPool& cpu_pool, std::vector<PredictionBufferLease>* capacity_slots = nullptr);
 [[nodiscard]] std::size_t drain_encoding();
 [[nodiscard]] EvalSummary evaluate(std::size_t max_dets_per_image, mmltk::common::concurrency::WorkerPool& cpu_pool, std::vector<EvaluationMetricDetail>* details = nullptr);
 void settle(EvalSummary summary);

private:
 struct Impl;
 std::unique_ptr<Impl> impl_;
};
struct EvalPassResult {
 EvalSummary summary;
 PhaseTiming timing;
};
PhaseTiming elapsed_timing(std::chrono::steady_clock::time_point start, std::size_t images);
class TrainingValidationRuntime final {
public:
 TrainingValidationRuntime(const TrainRequest& options, RuntimeContext& runtime, std::unique_ptr<mmltk::backend::data::DatasetLoader> loader, size_t batch_size, EvaluationMetricSet metric_set,
  int64_t prediction_capacity, bool query_count_automatic);
 ~TrainingValidationRuntime();
 void begin_pass(bool capacity_only = false);
 void bind_model(const NativeRfDetrModel&, std::optional<std::uint64_t> version, EvaluatedWeights);
 [[nodiscard]] std::size_t admitted_images() const noexcept;
 [[nodiscard]] std::size_t lane_capacity() const noexcept;
 [[nodiscard]] ExecutionFacts execution_facts() const;
 [[nodiscard]] std::size_t admit_lane();
 [[nodiscard]] std::uintptr_t active_stream() const;
 [[nodiscard]] NativeRfDetrModel& active_model();
 [[nodiscard]] PostprocessLane& active_postprocess();
 [[nodiscard]] TrainingEventOwner& events();
 void submitted();
 void release_oldest();
 void drain();
 void cancel() noexcept;
 torch::Tensor preprocess(const mmltk::backend::data::Batch& batch);
 void record_preprocess_consumer(cudaStream_t stream);
 RuntimeContext& runtime();
 size_t batch_size() const;
 mmltk::backend::data::DatasetLoader& loader();
 [[nodiscard]] DatasetBatchLease loader_checkout();
 bool amp_enabled() const noexcept;
 at::ScalarType inference_dtype() const noexcept;
 torch::Tensor nested_mask() const;
 mmltk::common::concurrency::WorkerPool& lane_pool();
 TrainingEvaluationRunOwner& evaluation_run() noexcept;
 std::vector<EvaluationMetricDetail>* held_out = nullptr;
 void sample_pixels(const mmltk::backend::data::Batch&, std::int64_t row);
 void sample_outputs(const PostprocessedBatch&, std::int64_t row);
 void draw_sample(const RenderSampleOptions&);
 void finish_pass(EvalSummary);
 std::size_t detection_limit() const noexcept;
 bool automatic_detection_limit() const noexcept;
 bool query_count_automatic() const noexcept;

private:
 friend struct testsupport::EvaluationSampleTestAccess;
 decltype(&cudaStreamSynchronize) settle_filter_ = &cudaStreamSynchronize;
 struct Impl;
 mmltk::frameworks::gpu::TerminalCudaRetirementOwner retirement_{1U};
 mmltk::frameworks::gpu::TerminalCudaRetirementLease lease_ = mmltk::frameworks::gpu::ReserveTerminalCudaLease(retirement_);
 std::shared_ptr<Impl> impl_;
};
EvalPassResult evaluate_model(const TrainRequest& options, TrainingValidationRuntime& validation, NativeRfDetrModel& model, EvaluationPurpose purpose, EvaluatedWeights evaluated_weights,
 std::optional<int> current_epoch, std::optional<std::uint64_t> parameter_version = std::nullopt, const std::function<void(const PhaseTiming&, std::size_t)>& progress = {},
 bool capacity_only = false);
mmltk::backend::data::DatasetLoader::Config make_loader_config(const std::string& compiled_path, size_t batch_size, bool shuffle, int prefetch_factor, int gather_workers,
 const std::string& cpu_affinity, int device_id, uint64_t seed, uint32_t batch_shard_rank = 0, uint32_t batch_shard_count = 1);
}  // namespace mmltk::backend::models::rfdetr
