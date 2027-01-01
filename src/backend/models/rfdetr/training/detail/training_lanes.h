#pragma once
#include "backend/models/rfdetr/core/supervision/criterion_terms.h"
#include "backend/models/rfdetr/core/detection_statistics.h"
#include "common/concurrency/worker_pool.h"
#include <cstddef>
#include <cstdint>
#include <exception>
#include <future>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>
#include <ATen/cuda/CUDAEvent.h>
#include "backend/ml/cuda/shared_cuda_event.h"
#include "backend/ml/cuda/torch_cuda_utils.h"
#include "backend/models/rfdetr/core/runtime.h"
#include "backend/models/rfdetr/contract/workflow_requests.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "backend/models/rfdetr/training/optimization/training_ops_private.h"
#include "training_scalar_packet.h"
#include "backend/models/rfdetr/training/distributed/detail/training_gradient_reducer.h"

namespace mmltk::backend::data {
struct Batch;
class DatasetLoader;
struct DatasetIndexSchedule;
}  // namespace mmltk::backend::data

namespace mmltk::frameworks::gpu {
class DeviceContext;
}

namespace mmltk::backend::models::rfdetr {
class DatasetBatchLease;
struct PreparedTargets;
class TrainingDonorHistory;
struct TrainingDonorDescriptor;
struct TrainingRankSlice;
struct TrainingRunObservation;

namespace testsupport {
/// Allows fixtures to observe annotation lookahead and inspect lane replicas.
struct TrainingPreparationTestAccess;
}  // namespace testsupport
/// Uses the ML CUDA stream and event owners for lane work.
namespace torch_cuda = mmltk::backend::ml::cuda;

/// Returns detached loss and metric tensors from one worker with its completion fence.
struct TrainLaneResult {
  /// Detached total criterion loss for this contribution.
  torch::Tensor loss;
  /// Detached classification component used in training metrics.
  torch::Tensor class_loss;
  /// Detached box component used in training metrics.
  torch::Tensor box_loss;
  /// Ordered scalar contributions for the reflected training metric packet.
  TrainingScalarPacket::Tensors scalars;
  /// Detection statistics accumulated with the loss metrics.
  DetectionStatisticsPacket::Tensors statistics;
  /// Detached scalar terms bounded by the active model's criterion schema.
  CriterionResult loss_terms;
  /// Completion event borrowed from the lane until this wave settles.
  at::cuda::CUDAEvent* ready_event = nullptr;
  /// Marks a cancelled input read that published zero target count.
  bool read_cancelled{};
};

/// Retains bounded detached term diagnostics until an attempt's numerical decision.
class TrainingLossReport final {
public:
  /// Clears prior values while keeping the established criterion order.
  void begin_attempt();
  /// Retains the first nonfinite value per term on device and rejects schema drift.
  void accumulate(CriterionResult terms);
  /// Formats nonfinite loss terms in lexical order and inspects named parameters and gradients on
  /// failure.
  [[nodiscard]] std::string details(const std::vector<torch::Tensor>& parameters,
                                    const std::vector<std::string>& names) const;
  /// Constructs the numerical failure exception with available term and parameter diagnostics.
  [[nodiscard]] std::runtime_error failure(const std::vector<torch::Tensor>& parameters,
                                           const std::vector<std::string>& names) const;

private:
  /// Criterion identities in the first contribution's validated order.
  std::vector<CriterionKey> terms_;
  /// Reusable detached term handles for a single batched device selection.
  std::vector<torch::Tensor> incoming_;
  /// Device vector preserving failed terms across later contributions.
  torch::Tensor values_;
};

/// Records an event on the selected device's current Torch stream when the pool can provide a
/// lease.
std::optional<mmltk::backend::ml::cuda::CudaEventPool::Lease> record_current_stream_event(
    mmltk::backend::ml::cuda::CudaEventPool&, int, const char*);
/// Creates a training replica with copied model tensors and class layout on the requested CUDA
/// device.
[[nodiscard]] std::shared_ptr<NativeRfDetrModel> make_train_lane_model(NativeRfDetrModel&,
                                                                       int device_id);
/// Rejects multiple training lanes for a model containing running-statistics buffers.
void ensure_train_lane_model_supported(NativeRfDetrModel&, int);

/// Coordinates physical model lanes, input staging and one prospective annotation draw.
class TrainingLanes final {
public:
  /// Reserves one target staging slot per accumulation step, with a minimum of two for independent
  /// uploads.
  [[nodiscard]] static constexpr std::size_t target_staging_depth(int accumulation_steps) noexcept {
    return accumulation_steps > 2 ? static_cast<std::size_t>(accumulation_steps) : 2U;
  }

  /// Builds streams, model bindings and input scratch using a borrowed runtime and loader, with
  /// optional shared workers and observation.
  TrainingLanes(const TrainRequest&, RuntimeContext&, mmltk::backend::data::DatasetLoader&,
                std::shared_ptr<NativeRfDetrModel>, const std::vector<std::string>&, int lane_count,
                std::size_t local_batch, const mmltk::frameworks::gpu::DeviceContext&,
                std::function<void(std::exception_ptr)> failure = {},
                std::shared_ptr<mmltk::common::concurrency::WorkerPool> workers = {},
                const TrainingRunObservation* observation = nullptr);
  /// Closes admission and retires outstanding worker and GPU resources.
  ~TrainingLanes();
  /// Prevents copying live lane reservations and CUDA event state.
  TrainingLanes(const TrainingLanes&) = delete;
  /// Disallows overwriting a lane set by copying active workers.
  TrainingLanes& operator=(const TrainingLanes&) = delete;
  /// Queues one annotation-only lookahead after dispatch, waiting only for its lane's host scratch
  /// and deferring errors to next admission. The worker never checks out future pixels.
  void prepare_next(
      std::size_t lane_index, TrainingDonorHistory&,
      std::shared_ptr<const mmltk::backend::data::DatasetIndexSchedule>, TrainingRankSlice,
      std::uint64_t seed, int epoch, int rank, std::uint64_t microbatch, bool include_masks,
      std::optional<std::span<const TrainingDonorDescriptor>> planned_donors = std::nullopt);
  /// Joins a pending lookahead and propagates its failure or cancellation at admission.
  void await_preparation();
  /// Reports whether a prospective draw is retained, including work still in flight.
  [[nodiscard]] bool has_prepared() const noexcept;
  /// Discards an unadmitted draw without surfacing its speculative failure, retiring all actual
  /// consumers and propagating any retirement error.
  void discard_prepared();
  // CLEANUP-IGNORE: This API declaration repeats its out-of-line definition's parameter types, not implementation.
  /// Transfers a batch lease to the selected worker for forward and gradient submission, returning
  /// a future for detached results.
  std::future<TrainLaneResult> enqueue(
      DatasetBatchLease checkout,
      const mmltk::backend::ml::cuda::CudaEventPool::Lease* params_ready,
      std::size_t admitted_microbatches, double gradient_scale, size_t parameter_version,
      const DetectionConfig& detection_config, int device_id, std::uint64_t seed, int epoch,
      int rank, std::uint64_t augmentation_sequence, bool amp_enabled,
      at::ScalarType autocast_dtype, TrainingSupervisionRoute route,
      std::shared_ptr<TrainingTargetCounts> normalizer, TrainingGradientReducer& reducer,
      std::size_t lane_index, std::span<const TrainingDonorDescriptor> donors,
      bool synchronized_normalization = false);
  /// Orders the current device stream after the lane event and records result tensor use on that
  /// stream.
  void settle(TrainLaneResult&, int device_id);
  /// Returns ordered gradient leaf handles per lane for reducer hook installation.
  [[nodiscard]] std::vector<std::vector<torch::Tensor>> gradient_leaves() const;
  /// Refreshes retained replicas, active gradient names and augmentation settings at a drained
  /// epoch boundary.
  void reconfigure(NativeRfDetrModel&, const std::vector<std::string>& active_names,
                   const GpuAugmentationConfig&, int batch_size, CompilationMode);
  /// Harvests completed supervision timing from each lane model.
  void harvest_timing();
  /// Discards lookahead and waits for every pending target copy, preserving the first settlement
  /// error.
  void settle_targets();

private:
  friend struct testsupport::TrainingPreparationTestAccess;
  /// Optional fixture callback receiving prepared targets or an exception without adding
  /// synchronization when unset.
  using PreparationObserver =
      std::function<void(const PreparedTargets*, std::uintptr_t, std::exception_ptr)>;
  /// Receives the prospective draw's completion for opted-in fixture observation.
  PreparationObserver preparation_completed_;
  /// Optional fixture hook invoked before a worker publishes its target count.
  std::function<void(std::size_t)> before_count_publication_;
  /// Borrows the selected model replica with bounds-checked lane lookup.
  [[nodiscard]] NativeRfDetrModel& test_model(std::size_t lane);
  /// Requires successful preparation and matching lane, draw identity, image source and ordered
  /// sample indices.
  void require_prepared_batch(const mmltk::backend::data::Batch&, std::size_t lane, int epoch,
                              int rank, std::uint64_t microbatch) const;
  /// Stops admission and settles workers and streams, transferring unsettled resources to terminal
  /// custody.
  void retire() noexcept;
  struct Impl;
  /// Reserved CUDA retirement lease for lane state that cannot safely be released.
  mmltk::frameworks::gpu::ReservedCudaRetirement retirement_;
  /// Owns worker contexts and preparation state shared with outstanding lane work.
  std::shared_ptr<Impl> impl_;
};
}  // namespace mmltk::backend::models::rfdetr
