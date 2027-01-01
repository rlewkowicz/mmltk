#pragma once
#include "backend/data/loading/dataset_loader.h"
#include "backend/models/rfdetr/contract/training_metrics.h"
#include "backend/models/rfdetr/contract/workflow_requests.h"
#include "backend/models/rfdetr/core/evaluation.h"
#include "backend/models/rfdetr/core/model_fwd.h"
#include "backend/models/rfdetr/core/runtime.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include <array>
#include <span>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include <cuda_runtime.h>
#include <torch/types.h>
#include "backend/ml/cuda/shared_cuda_event.h"
#include "backend/ml/cuda/torch_cuda_utils.h"
#include "backend/models/rfdetr/core/postprocess.h"
#include "backend/models/rfdetr/core/evaluator.h"
#include "backend/models/rfdetr/core/dataset_batch_lease.h"
#include "common/concurrency/worker_pool.h"

namespace mmltk::backend::models::rfdetr {
struct RenderSampleOptions;

namespace testsupport {
struct EvaluationSampleTestAccess;
}

/// Associates one staged prediction row with its compiled source and evaluator identity.
struct PredictionBatchMetadata {
  /// Zero-based compiled dataset slot of an eligible image, preserving gaps between eligible slots.
  std::int64_t dataset_index = 0;
  /// One-based evaluator identifier derived from the compiled slot.
  std::int64_t image_id = 0;
};

/// Replaces metadata in batch order, rejecting missing indices, ineligible slots and
/// unrepresentable evaluator identifiers.
void prepare_prediction_batch_metadata(std::vector<PredictionBatchMetadata>& metadata,
                                       const mmltk::backend::data::Batch& batch);

/// Fixes metric and staging capacities for an evaluation run.
struct EvaluationRunConfig final {
  /// Selects box metrics with optional mask or keypoint evaluation.
  EvaluationMetricSet metric_set = EvaluationMetricSet::BBox;
  /// Positive maximum image count per staged batch.
  std::size_t batch_capacity = 1U;
  /// Positive number of predictions provisioned per image.
  std::size_t prediction_capacity = 1U;
  /// Positive number of readback streams bounded by available batches, with one lane allowed for an
  /// empty source.
  std::size_t lane_count = 1U;
  /// Available batch count used to cap slot allocation and matching receipts.
  std::size_t admitted_batches = 1U;
  /// Positive CPU worker count used to size matching concurrency.
  std::size_t matching_workers = 1U;
  /// Compiled mask height in pixels, positive for mask staging.
  std::uint32_t image_height = 0U;
  /// Compiled mask width in pixels, positive for mask staging.
  std::uint32_t image_width = 0U;
  /// Nonnegative CUDA ordinal owning readback streams and buffers.
  int device_id = 0;
  /// Enables allocation of per-batch timing events and pass statistics.
  bool profile = false;
};

/// Reports current admission and reduction progress independently of final metrics.
struct EvaluationRunProgress final {
  /// Batch jobs accepted by prediction lanes this pass.
  std::size_t submitted_batches = 0U;
  /// Images reduced from completed CPU matching receipts.
  std::size_t completed_images = 0U;
  /// Submitted batches still awaiting matching reduction or capacity release.
  std::size_t in_flight_batches = 0U;
  /// Marks a pass ended through cancellation.
  bool cancelled = false;
  /// Indicates that the final result or cancellation outcome is available.
  bool terminal = false;
};

/// Preserves the settled metrics and counts or the cancellation outcome.
struct EvaluationRunTerminal final {
  /// Final evaluation metrics, default-initialized for a cancelled run.
  EvalSummary summary{};
  /// Images matched before settlement or cancellation.
  std::size_t image_count = 0U;
  /// Reference categories available at the terminal boundary.
  std::size_t category_count = 0U;
  /// Distinguishes a cancelled pass from normal metric settlement.
  bool cancelled = false;
};

/// Provides model, dataset and execution facts for one validation profile entry.
struct EvaluationProfileSetup {
  /// Destination to which the completed pass appends one JSON record.
  std::filesystem::path jsonl_path;
  /// Identifies the evaluation caller that initiated profiling.
  std::string event_source;
  /// Identifies the evaluated weights or test source.
  std::string model_source;
  /// Precision expected from the resolved inference policy.
  std::string expected_precision;
  /// Optional validation pass number, one-based for training epochs.
  std::optional<int> validation_pass;
  /// Metrics enabled for the admitted dataset and model.
  EvaluationMetricSet metric_set = EvaluationMetricSet::BBox;
  /// Configured image capacity per forward batch.
  size_t batch_size = 0;
  /// Compiled image rows in pixels.
  size_t image_height = 0;
  /// Compiled image columns in pixels.
  size_t image_width = 0;
  /// Initial model query count, updated from observed prediction logits.
  size_t query_count = 0;
  /// Maximum instance count per image stored in the dataset.
  size_t persisted_max_instances_per_image = 0;
  /// Effective per-image detection limit after dataset and request resolution.
  size_t resolved_detection_cap = 0;
  /// Classifier output width initialized from the model and refreshed from predictions.
  size_t class_count = 0;
  /// Records whether query capacity was determined automatically.
  bool query_count_automatic = false;
  /// Records whether the detection cap was derived automatically.
  bool detection_cap_automatic = false;
  /// Monotonic origin for the full pass wall-clock duration.
  std::chrono::steady_clock::time_point started_at = std::chrono::steady_clock::now();
};

/// Combines pass setup with observed model output, timing and transfer counters.
struct EvaluationProfileRecord final : EvaluationProfileSetup {
  /// Observed prediction logit scalar type rendered as a profile label.
  std::string precision;
  /// Observed bounding-box scalar type rendered as a profile label.
  std::string box_precision;
  /// Whether Torch allows flash scaled dot-product attention.
  bool sdp_flash_enabled = false;
  /// Whether Torch allows memory-efficient scaled dot-product attention.
  bool sdp_mem_efficient_enabled = false;
  /// Whether Torch allows the mathematical scaled dot-product attention backend.
  bool sdp_math_enabled = false;
  /// Whether Torch allows cuDNN scaled dot-product attention.
  bool sdp_cudnn_enabled = false;
  /// Query count retained from setup for comparison with actual outputs.
  size_t resolved_query_count = 0;
  /// Query dimension observed in the backend's classification output.
  size_t backend_query_count = 0;
  /// Total prediction bytes staged for CPU matching, including available counts, masks and joints.
  size_t transferred_bytes = 0;
  /// Subset of transferred bytes occupied by packed masks.
  size_t mask_transferred_bytes = 0;
  /// Highest combined number of lane submissions and pending image matches.
  size_t peak_in_flight_tasks = 0;
  /// Highest combined number of submitted readbacks and unreduced batch receipts.
  size_t peak_in_flight_slots = 0;
  /// Cumulative host seconds spent waiting for loader readiness.
  double loader_wait_seconds = 0.0;
  /// CUDA seconds spent normalizing and preparing model inputs.
  double preprocessing_seconds = 0.0;
  /// CUDA seconds spent executing the validation model.
  double model_forward_seconds = 0.0;
  /// CUDA seconds spent projecting, filtering and clipping outputs.
  double postprocess_seconds = 0.0;
  /// Accumulated host nanoseconds waiting for device-to-host prediction transfers.
  std::atomic<uint64_t> d2h_wait_nanoseconds{0};
  /// Nanosecond counter reserved for CPU prediction encoding.
  std::atomic<uint64_t> cpu_encode_nanoseconds{0};
  /// Accumulated worker nanoseconds spent matching settled predictions.
  std::atomic<uint64_t> cpu_match_nanoseconds{0};
  /// Host nanoseconds spent reducing final dataset metrics and retaining requested detail.
  std::atomic<uint64_t> final_sort_ap_nanoseconds{0};
  /// Combined bounding-box and mask overlap candidate count.
  std::atomic<size_t> iou_candidate_count{0};
  /// Overlap candidates specific to segmentation masks.
  std::atomic<size_t> mask_iou_candidate_count{0};
  /// Number of matched image tasks carrying a mask view.
  std::atomic<size_t> mask_task_count{0};
};

/// Captures globally enabled Torch attention backends for the profile.
void capture_sdp_backend_flags(EvaluationProfileRecord& profile);
/// Returns a static fp32, fp16 or bf16 label, falling back to other for unrecognized scalar types.
const char* evaluation_precision_name(at::ScalarType scalar_type) noexcept;

/// Owns reusable CUDA start and stop events for the three measured batch phases.
class EvaluationCudaBatchTiming final {
public:
  /// Indexes the timed stages of one model evaluation batch.
  enum class Phase : std::uint8_t {
    /// Measures normalization and fixed-shape input preparation.
    Preprocessing = 0,
    /// Measures final-output inference on the selected model clone.
    ModelForward = 1,
    /// Measures conversion of model outputs into clipped predictions.
    Postprocess = 2,
  };
  /// Allocates six timing events and releases any already created if allocation fails.
  EvaluationCudaBatchTiming();
  /// Destroys all remaining timing event handles.
  ~EvaluationCudaBatchTiming();
  /// Prevents two objects from owning the same batch event handles.
  EvaluationCudaBatchTiming(const EvaluationCudaBatchTiming&) = delete;
  /// Disallows overwriting allocated timing markers by copying.
  EvaluationCudaBatchTiming& operator=(const EvaluationCudaBatchTiming&) = delete;
  /// Records the specified phase's start on a CUDA stream.
  void record_start(Phase phase, cudaStream_t stream);
  /// Records the specified phase's stop on a CUDA stream.
  void record_stop(Phase phase, cudaStream_t stream);
  /// Waits for the postprocess stop and adds all three phase durations to the profile in seconds.
  void accumulate(EvaluationProfileRecord& profile) const;

private:
  /// Maps a phase and endpoint to its paired event array position.
  static constexpr size_t event_index(const Phase phase, const bool stop) {
    return static_cast<size_t>(phase) * 2U + static_cast<size_t>(stop);
  }

  /// Converts a measured CUDA event interval from milliseconds to seconds.
  double elapsed_seconds(Phase phase) const;
  /// Releases created event handles and clears them without throwing.
  void destroy_events() noexcept;
  /// Three pairs of event handles ordered by phase with each start immediately before its stop.
  std::array<cudaEvent_t, 6> events_{};
};

/// Borrows one batch timing record until explicit return to its pool.
struct EvaluationCudaTimingLease {
  /// Non-owning timing record pointer, null when no lease is held.
  EvaluationCudaBatchTiming* timing = nullptr;
  /// Pool position required for validating return of this record.
  size_t slot_index = 0;

  /// Reports whether the lease contains a timing record.
  explicit inline operator bool() const noexcept { return timing != nullptr; }
};

/// Owns a fixed set of event records recycled across measured batches.
class EvaluationCudaTimingPool final {
public:
  /// Preallocates one event set per slot and rejects zero capacity.
  explicit EvaluationCudaTimingPool(size_t slot_count);
  /// Borrows an available record and throws immediately on exhaustion.
  EvaluationCudaTimingLease acquire();
  /// Checks the slot and pointer against the pool, returns the index and clears the lease.
  void release(EvaluationCudaTimingLease& lease);

private:
  /// Stable event record owners backing outstanding leases.
  std::vector<std::unique_ptr<EvaluationCudaBatchTiming>> slots_;
  /// Stack of indices available for timing new batches.
  std::vector<size_t> free_slots_;
};

/// Stores the evaluator's compact match facts for one prediction.
using CompactImageMatchRecord = EvaluationDatasetOwner::MatchRecord;
/// Groups the evaluator's match rows and overlap counts for a single image.
using ImageEvaluationMatches = EvaluationDatasetOwner::ImageMatches;

/// Owns reusable pinned host rows for detection metadata and valid counts.
struct PinnedBBoxPredictionBuffers {
  /// Float confidence matrix indexed by image and prediction.
  torch::Tensor scores_cpu;
  /// Signed 64-bit category matrix aligned with confidence rows.
  torch::Tensor labels_cpu;
  /// Float coordinates with four consecutive elements per prediction.
  torch::Tensor boxes_cpu;
  /// Signed 64-bit number of valid predictions per image.
  torch::Tensor counts_cpu;
  /// Reserved image rows in each host tensor.
  int64_t batch_capacity = 0;
  /// Reserved detections per image before any required growth.
  int64_t prediction_capacity = 0;
  /// Grows host tensors to accommodate both requested counts while preserving larger existing
  /// capacities.
  void ensure_capacity(int64_t batch_count, int64_t prediction_count);
};

/// Pairs reusable device packing storage with pinned host segmentation bytes.
struct PinnedMaskPredictionBuffers {
  /// Pinned bytes receiving packed masks for CPU matching.
  torch::Tensor masks_cpu;
  /// CUDA byte tensor used to pack boolean prediction masks.
  torch::Tensor masks_gpu;
  /// Number of original mask rows in pixels.
  uint32_t mask_height = 0;
  /// Number of original mask columns in pixels.
  uint32_t mask_width = 0;
  /// Bytes per mask, rounding the pixel count up to whole bytes.
  int64_t packed_mask_bytes = 0;
  /// Reuses matching mask storage or allocates host and device buffers for the supplied capacities
  /// and pixel geometry.
  void ensure_capacity(int64_t batch_count, int64_t prediction_count, int64_t batch_capacity,
                       int64_t prediction_capacity, uint32_t height, uint32_t width, int device_id);
};
/// Tracks exclusive filling, pending readback and shared CPU consumption of one slot.
enum class PredictionSlotState : std::uint8_t {
  /// Makes the slot available for a new producer.
  Free,
  /// A producer has reserved the slot and may enqueue transfers.
  GpuFilling,
  /// The readiness event covers a submitted device-to-host copy.
  D2HPending,
  /// Readback has settled and CPU image matchers may share the slot.
  CpuMatching,
};

/// Supplies synchronization operations for successful and partially submitted transfers.
struct PredictionSettlement {
  /// Waits for a recorded slot completion event.
  decltype(&cudaEventSynchronize) event = &cudaEventSynchronize;
  /// Settles a stream when submission failed before a reliable event was recorded.
  decltype(&cudaStreamSynchronize) stream = &cudaStreamSynchronize;
};

/// Keeps one image batch's metadata, device sources and pinned outputs alive through matching.
struct PinnedPredictionBuffers {
  /// Ordered sample identities shared by the slot's host views.
  std::vector<PredictionBatchMetadata> images;
  /// Pinned detection rows and valid counts for all active images.
  PinnedBBoxPredictionBuffers bbox;
  /// Reusable float32 device workspace for compact joint coordinates.
  torch::Tensor keypoint_xy_gpu;
  /// Pinned float32 host workspace receiving packed joint coordinates.
  torch::Tensor keypoint_xy_cpu;
  /// Optional paired mask storage required for segmentation readback.
  std::optional<PinnedMaskPredictionBuffers> mask;
  /// CUDA event recorded after the final transfer into this slot.
  cudaEvent_t ready_event = nullptr;
  /// CUDA ordinal required when waiting on or destroying the slot event.
  int event_device_id = -1;
  /// Atomic handoff state coordinating the producer and host readers.
  std::atomic<PredictionSlotState> state{PredictionSlotState::Free};
  /// Serializes the first readiness wait across concurrent image matchers.
  std::mutex consume_mutex;
  /// Retains source prediction tensors until successful copy settlement.
  PostprocessedBatch pending_gpu;
  /// Event and stream wait operations used on ordinary and exceptional paths.
  PredictionSettlement settlement;
  /// Latched CUDA failure preventing unsafe buffer reuse.
  cudaError_t settlement_failure = cudaSuccess;
  /// Waits for pending copies and releases device sources on success. Serialize concurrent callers
  /// with the slot's consume mutex.
  cudaError_t wait_for_readback() noexcept;
  /// Settles a supplied partial stream or the recorded event on its owning device and latches
  /// errors.
  void settle_copy(cudaStream_t partial_stream) noexcept;
  /// Permits mask allocation or shape replacement when a staged prediction differs.
  bool allow_mask_reconfiguration = false;
  /// Destroys the slot event on its owning device and attempts to restore prior device selection.
  ~PinnedPredictionBuffers();
  /// Recreates the readiness event when the owning device changes and reuses it otherwise.
  void ensure_ready_event(int device_id);
  /// Checks floating CUDA joint shape and limits, packing only XY into a pinned view readable after
  /// settlement.
  torch::Tensor stage_keypoint_xy(const torch::Tensor& source, std::int64_t batch_count,
                                  std::int64_t prediction_count);
  /// Atomically requires the expected slot state and throws on an invalid transition.
  void transition(PredictionSlotState expected, PredictionSlotState next, const char* operation);
};

/// Shares prediction storage together with the guard responsible for returning its slot.
struct PredictionBufferLease {
  /// Pinned and device buffers retained for all readers of the staged batch.
  std::shared_ptr<PinnedPredictionBuffers> buffers;
  /// The last shared guard release settles outstanding readback and returns or retires the slot.
  std::shared_ptr<void> release_guard;
};

/// Sets fixed detection capacity, optional mask geometry and wait operations per slot.
struct PredictionBufferConfig {
  /// Positive maximum images held by one prediction slot.
  int64_t batch_capacity = 0;
  /// Positive number of detection entries reserved per image.
  int64_t prediction_capacity = 0;
  /// Optional positive height and width in pixels for preallocated mask storage.
  std::optional<std::pair<uint32_t, uint32_t>> mask_shape;
  /// Nonnegative CUDA device ordinal for events and packing buffers.
  int device_id = -1;
  /// Allows a mismatched mask layout to be provisioned during staging.
  bool allow_mask_reconfiguration = false;
  /// Required event and stream settlement functions shared by newly created slots.
  PredictionSettlement settlement{};
};

/// Provides bounded blocking access to prediction buffers through shared lifetime guards.
class PredictionBufferSlotPool final
    : public std::enable_shared_from_this<PredictionBufferSlotPool> {
public:
  /// Preallocates a positive slot count and validates dimensions, device and settlement operations.
  PredictionBufferSlotPool(size_t slot_count, const PredictionBufferConfig& config);
  /// Waits for a free slot or terminal retirement and returns a shared lease from a shared-owned
  /// pool.
  PredictionBufferLease acquire();

  /// Returns the fixed number of allocated slots including occupied ones.
  [[nodiscard]] std::size_t capacity() const noexcept { return slots_.size(); }

private:
  /// Settles any outstanding copy on last release, retiring the pool and waking all waiters after
  /// failure.
  void release(size_t slot_index) noexcept;
  /// Reserved owner preventing release of a pool with uncertain CUDA reads.
  mmltk::frameworks::gpu::ReservedCudaRetirement retirement_;
  /// Protects free-slot bookkeeping and terminal handoff.
  std::mutex mutex_;
  /// Wakes blocked producers on slot return or terminal failure.
  std::condition_variable cv_;
  /// Stable shared allocation owners for every readback slot.
  std::vector<std::shared_ptr<PinnedPredictionBuffers>> slots_;
  /// Stack of reusable indices, excluding outstanding leases.
  std::vector<size_t> free_slots_;
};

/// Borrows active pinned detection prefixes for one staged batch.
struct StagedBBoxPredictionBatch {
  /// Confidence values for each padded prediction row.
  torch::Tensor scores_cpu;
  /// Integer categories aligned with each staged score.
  torch::Tensor labels_cpu;
  /// Four contiguous coordinates per prediction in the active prefix.
  torch::Tensor boxes_cpu;
  /// Valid prediction counts per image, defaulting to the active score row width when source counts
  /// are absent.
  torch::Tensor counts_cpu;
};

/// Describes active packed mask bytes and their original image geometry.
struct StagedMaskPredictionBatch {
  /// Leased pinned byte view with one packed bit per mask pixel.
  torch::Tensor masks_cpu;
  /// Unpacked row count used to interpret each foreground bitset.
  uint32_t height = 0;
  /// Unpacked column count used for linear pixel addressing.
  uint32_t width = 0;
};

/// Keeps active prediction views and their readiness fence together until CPU readers finish.
struct StagedPredictionBatch {
  /// Borrowed identity rows backed by the prediction slot's metadata vector.
  std::span<PredictionBatchMetadata> images;
  /// Pinned detection prefixes to consume only after the slot settles.
  StagedBBoxPredictionBatch bbox;
  /// Packed mask view present for staged segmentation output.
  std::optional<StagedMaskPredictionBatch> mask;
  /// Per-image detection limit applied within each category during matching.
  size_t max_dets_per_image = 0;
  /// Shared slot guard retained by queued match tasks.
  PredictionBufferLease lease;
  /// Optional staged XY coordinates aligned with boxes and class labels.
  std::optional<torch::Tensor> keypoint_xy_cpu;
};

/// Pairs an ordered prediction transfer stream with bounded host staging capacity.
struct EvaluationPredictionLane {
  /// CUDA stream that waits for forward output before staging predictions.
  mmltk::backend::ml::cuda::TorchCudaStream stream;
  /// Shared readback pool dedicated to this lane's round-robin batches.
  std::shared_ptr<PredictionBufferSlotPool> slot_pool;
};

/// Move-only job producing one leased prediction batch on the supplied lane.
using EvaluationLaneWork =
    std::move_only_function<StagedPredictionBatch(EvaluationPredictionLane&)>;
/// Queues prediction copies into a matching device slot on a nonnull stream, validating capacities,
/// shapes and any required keypoint catalog.
StagedPredictionBatch stage_prediction_batch(
    PostprocessedBatch batch, size_t category_count, size_t max_dets_per_image,
    PredictionBufferLease lease, int device_id, void* stream_handle,
    std::shared_ptr<const mmltk::backend::data::catalog::ClassCatalog> catalog = {});
/// Transfers the staged batch to shared image matching tasks, retaining its lease and borrowing any
/// profile until completion.
void enqueue_prediction_batch_matching(EvaluationMatchQueue&,
                                       mmltk::common::concurrency::WorkerPool&,
                                       StagedPredictionBatch&&, EvaluationProfileRecord*);

/// Owns bounded readback, CPU matching and optional profiling for a sequence of evaluation passes.
class TrainingEvaluationRunOwner final {
public:
  /// Allocates lane and matching capacity from a validated fixed configuration.
  explicit TrainingEvaluationRunOwner(EvaluationRunConfig config);
  /// Cancels and drains outstanding pass work before releasing owned resources.
  ~TrainingEvaluationRunOwner();
  /// Transfers the pending queues and their lifetime obligations.
  TrainingEvaluationRunOwner(TrainingEvaluationRunOwner&&) noexcept;
  /// Releases existing pass state and takes ownership of another evaluation run.
  TrainingEvaluationRunOwner& operator=(TrainingEvaluationRunOwner&&) noexcept;
  /// Prevents duplication of lane, dataset and matching queue ownership.
  TrainingEvaluationRunOwner(const TrainingEvaluationRunOwner&) = delete;
  /// Disallows assigning shared responsibility for outstanding evaluation work.
  TrainingEvaluationRunOwner& operator=(const TrainingEvaluationRunOwner&) = delete;
  /// Clears predictions and pass counters only after dataset loading and complete drainage.
  void begin();
  /// Drains outstanding work without throwing and retains a cancelled outcome unless already
  /// terminal.
  void cancel() noexcept;
  /// Returns a snapshot of submission, reduction and terminal state.
  [[nodiscard]] EvaluationRunProgress progress() const noexcept;
  /// Returns the settled or cancelled outcome once available.
  [[nodiscard]] std::optional<EvaluationRunTerminal> terminal() const;
  /// Installs compiled ground truth and a matching queue, rejecting replacement during active work.
  void load_dataset(const mmltk::backend::data::CompiledDataset& source);
  /// Borrows the mutable evaluation dataset after successful loading.
  [[nodiscard]] EvaluationDatasetOwner& dataset() noexcept;
  /// Borrows the loaded reference data and match results for inspection.
  [[nodiscard]] const EvaluationDatasetOwner& dataset() const noexcept;
  /// Number of submitted readback jobs still awaiting lane drainage.
  [[nodiscard]] std::size_t pending_lane_count() const noexcept;
  /// Number of matching batches awaiting ordered reduction, zero before dataset load.
  [[nodiscard]] std::size_t pending_encoding_count() const noexcept;
  /// Returns the selected lane's readback slot count and rejects an invalid lane index.
  [[nodiscard]] std::size_t prediction_slot_capacity(std::size_t lane) const;
  /// Returns the matching queue's batch capacity, zero before dataset load.
  [[nodiscard]] std::size_t encoding_capacity() const noexcept;
  /// Indicates when an older matching batch must drain before another can enter.
  [[nodiscard]] bool encoding_full() const noexcept;
  /// Reports whether this run owns optional pass timing and diagnostic storage.
  [[nodiscard]] bool profiling() const noexcept;
  /// Installs profiling metadata and snapshots attention settings, rejecting use when profiling is
  /// disabled.
  void configure_profile(EvaluationProfileSetup setup);
  /// Adds loader wait seconds when profile collection is active.
  void record_loader_wait(double seconds) noexcept;
  /// Records the start of a measured phase on the supplied stream for a nonempty lease.
  void record_timing_start(EvaluationCudaTimingLease lease, EvaluationCudaBatchTiming::Phase phase,
                           void* stream);
  /// Records the stop of a measured phase on the supplied stream for a nonempty lease.
  void record_timing_stop(EvaluationCudaTimingLease lease, EvaluationCudaBatchTiming::Phase phase,
                          void* stream);
  /// Updates the profile with observed logit and box precision, query count and classifier width.
  void record_model_output(std::string precision, std::string box_precision,
                           std::size_t query_count, std::size_t class_count);
  /// Reserves timing events in submission order, returning an empty lease when disabled.
  [[nodiscard]] EvaluationCudaTimingLease acquire_timing();
  /// Borrows the next round-robin lane's slot for both metadata and pinned prediction tensors.
  [[nodiscard]] PredictionBufferLease acquire_next_prediction_slot();
  /// Enqueues readback work, rejecting lane exhaustion or timing leases outside this run's
  /// acquisition order.
  void submit(mmltk::common::concurrency::WorkerPool& lane_pool, EvaluationLaneWork work,
              EvaluationCudaTimingLease timing);
  /// Moves the oldest readback into CPU matching or retains its lease for capacity measurement,
  /// requiring queue space.
  void drain_lane(mmltk::common::concurrency::WorkerPool& cpu_pool,
                  std::vector<PredictionBufferLease>* capacity_slots = nullptr);
  /// Reduces the oldest matching receipt and returns its completed image count.
  [[nodiscard]] std::size_t drain_encoding();
  /// Computes capped dataset metrics, optionally moves detail to the caller and writes any
  /// configured profile.
  [[nodiscard]] EvalSummary evaluate(std::size_t max_dets_per_image,
                                     mmltk::common::concurrency::WorkerPool& cpu_pool,
                                     std::vector<EvaluationMetricDetail>* details = nullptr);
  /// Records one final outcome only after all lane, matching and timing obligations have drained.
  void settle(EvalSummary summary);

private:
  struct Impl;
  /// Exclusively owns pass state transferred by moves and drained on destruction.
  std::unique_ptr<Impl> impl_;
};

/// Pairs the aggregate evaluation metrics with elapsed pass throughput.
struct EvalPassResult {
  /// Detection and any requested mask or keypoint metrics for the completed pass.
  EvalSummary summary;
  /// Elapsed seconds, images per second and processed image count.
  PhaseTiming timing;
};

/// Builds monotonic elapsed time and image throughput, using zero rate for nonpositive duration.
PhaseTiming elapsed_timing(std::chrono::steady_clock::time_point start, std::size_t images);

/// Reuses validation-specific inference lanes, prediction buffers and dataset state across training
/// evaluations.
class TrainingValidationRuntime final {
public:
  /// Takes the compiled loader and resolves supported metrics, precision, lane capacity and fixed
  /// prediction storage.
  TrainingValidationRuntime(const TrainRequest& options, RuntimeContext& runtime,
                            std::unique_ptr<mmltk::backend::data::DatasetLoader> loader,
                            size_t batch_size, EvaluationMetricSet metric_set,
                            int64_t prediction_capacity, bool query_count_automatic);
  /// Attempts to flush sample output and drain work, retaining resources after uncertain CUDA
  /// completion.
  ~TrainingValidationRuntime();
  /// Starts an evaluation epoch or a capacity-only schedule limited to the available readback
  /// slots.
  void begin_pass(bool capacity_only = false);
  /// Drains prior work and refreshes inference clones unless source, explicit version and weight
  /// selection all match.
  void bind_model(const NativeRfDetrModel&, std::optional<std::uint64_t> version, EvaluatedWeights);
  /// Returns the smaller of reference image count and current loader admission.
  [[nodiscard]] std::size_t admitted_images() const noexcept;
  /// Maximum simultaneous forward lanes after source and backend limits.
  [[nodiscard]] std::size_t lane_capacity() const noexcept;
  /// Returns resolved validation capacities and the reason for any lane limitation.
  [[nodiscard]] ExecutionFacts execution_facts() const;
  /// Acquires a forward lane and selects it for subsequent model and stream calls.
  [[nodiscard]] std::size_t admit_lane();
  /// Returns the native CUDA stream handle of the active lane.
  [[nodiscard]] std::uintptr_t active_stream() const;
  /// Borrows the active lane's inference clone after model binding.
  [[nodiscard]] NativeRfDetrModel& active_model();
  /// Borrows the bound active lane's class-aware prediction postprocessor.
  [[nodiscard]] PostprocessLane& active_postprocess();
  /// Borrows the event pool used to hand outputs to readback streams.
  [[nodiscard]] ml::cuda::CudaEventPool& events();
  /// Marks the active lane submitted for ordered completion.
  void submitted();
  /// Waits for the oldest forward lane and releases its producer scratch and completed sample-copy
  /// references.
  void release_oldest();
  /// Cancels an unsettled run and drains lane readers, throwing on retirement failure or terminal
  /// custody.
  void drain();
  /// Attempts sample flushing and drainage without throwing, retaining unsettled runtime resources
  /// in terminal custody.
  void cancel() noexcept;
  /// Returns the active lane's normalized input padded to the configured batch size.
  torch::Tensor preprocess(const mmltk::backend::data::Batch& batch);
  /// Records the stream using preprocessed inputs before permitting workspace reuse.
  void record_preprocess_consumer(cudaStream_t stream);
  /// Borrows the validation-specific execution context and CPU resources.
  RuntimeContext& runtime();
  /// Fixed validation batch capacity in images.
  size_t batch_size() const;
  /// Borrows the compiled dataset loader retained by this runtime.
  mmltk::backend::data::DatasetLoader& loader();
  /// Creates a batch checkout guard tied to loader lifetime and terminal retirement.
  [[nodiscard]] DatasetBatchLease loader_checkout();
  /// Reports whether to enable mixed precision during validation inference.
  bool amp_enabled() const noexcept;
  /// Returns the selected CUDA scalar type for evaluation.
  at::ScalarType inference_dtype() const noexcept;
  /// Shares the active lane's all-false spatial mask at full batch capacity.
  torch::Tensor nested_mask() const;
  /// Borrows the host workers responsible for asynchronous prediction readback.
  mmltk::common::concurrency::WorkerPool& lane_pool();
  /// Borrows this runtime's pass and matching owner.
  TrainingEvaluationRunOwner& evaluation_run() noexcept;
  /// Optional borrowed destination for detailed evaluation records through pass completion.
  std::vector<EvaluationMetricDetail>* held_out = nullptr;
  /// Retains one valid input row's pixels independently of the loader checkout.
  void sample_pixels(const mmltk::backend::data::Batch&, std::int64_t row);
  /// Keeps predictions for the selected row, settling a superseded row copy before replacement.
  void sample_outputs(const PostprocessedBatch&, std::int64_t row);
  /// Draws the retained image with nonnegative labels and scores above 0.35 after settling the
  /// filter stream.
  void draw_sample(const RenderSampleOptions&);
  /// Flushes samples and drains lanes before committing the supplied summary.
  void finish_pass(EvalSummary);
  /// Resolved maximum detections to match per image.
  std::size_t detection_limit() const noexcept;
  /// Reports whether the request delegated detection cap selection to the runtime.
  bool automatic_detection_limit() const noexcept;
  /// Reports whether query capacity was selected automatically.
  bool query_count_automatic() const noexcept;

private:
  friend struct testsupport::EvaluationSampleTestAccess;
  /// Stream synchronization operation guarding use of filtered sample outputs.
  decltype(&cudaStreamSynchronize) settle_filter_ = &cudaStreamSynchronize;
  struct Impl;
  /// Reserved custody for runtime allocations after failed CUDA drainage.
  mmltk::frameworks::gpu::ReservedCudaRetirement retirement_;
  /// Shared ownership unit for validation resources through normal completion or retirement.
  std::shared_ptr<Impl> impl_;
};

/// Evaluates the supplied model and restores its mode. Scheduled validation requires a zero-based
/// epoch and capacity-only passes drain readback without scoring.
EvalPassResult evaluate_model(
    const TrainRequest& options, TrainingValidationRuntime& validation, NativeRfDetrModel& model,
    EvaluationPurpose purpose, EvaluatedWeights evaluated_weights, std::optional<int> current_epoch,
    std::optional<std::uint64_t> parameter_version = std::nullopt,
    const std::function<void(const PhaseTiming&, std::size_t)>& progress = {},
    bool capacity_only = false);
/// Builds a sharded compiled loader configuration with absolute source path, at least one gather
/// worker and incomplete final batches dropped.
mmltk::backend::data::DatasetLoader::Config make_loader_config(
    const std::string& compiled_path, size_t batch_size, bool shuffle, int prefetch_factor,
    int gather_workers, const std::string& cpu_affinity, int device_id, uint64_t seed,
    uint32_t batch_shard_rank = 0, uint32_t batch_shard_count = 1);
}  // namespace mmltk::backend::models::rfdetr
