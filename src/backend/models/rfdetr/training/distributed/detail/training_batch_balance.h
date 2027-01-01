#pragma once
#include <array>
#include <ATen/cuda/CUDAEvent.h>
#include <cuda_runtime_api.h>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <inplace_vector>
#include <memory>
#include <vector>
#include "backend/models/rfdetr/contract/execution_plan.h"
#include "backend/models/rfdetr/contract/workflow_requests.h"

namespace mmltk::backend::models::rfdetr {
struct DistributedContext;
struct TrainingEpochDraws;

namespace detail {
/// Runs auxiliary work while restoring default CPU and selected CUDA generator state on success or
/// failure.
void with_preserved_training_generators(int device, std::function_ref<void()> work);
/// Number of scored attempts following a single warmup.
inline constexpr std::size_t kMeasuredBatchWindows = 3;
/// Seconds recorded for each measured calibration attempt.
using TrainingBatchWindows = std::array<double, kMeasuredBatchWindows>;

/// Collects concurrent rank timings, physical memory demand and worker capacity for one candidate.
struct TrainingBatchMeasurement final {
  /// Wall-clock seconds through optimizer and EMA drainage for each rank and window.
  std::inplace_vector<TrainingBatchWindows, kMaximumTrainingDevices> elapsed;
  /// CUDA event seconds through local lane readiness before final cross-rank gradient handoff.
  std::inplace_vector<TrainingBatchWindows, kMaximumTrainingDevices> input_and_compute;
  /// Measured card peaks, baseline usage and worker budgets for this placement.
  TrainingBatchGrant grant;
  /// Indicates that every card preserves its required reserve after measured incremental demand.
  bool feasible = true;
  /// Signals that at least one worker reached the search time limit.
  bool deadline{};
};

/// Returns the best feasible rank split and evidence supporting its use.
struct TrainingBatchAdmission final {
  /// Images assigned to each worker in rank order.
  std::vector<int> counts;
  /// Memory and worker capacity recorded for the accepted split.
  TrainingBatchGrant grant;
  /// Maximum rank duration in seconds for each measured window.
  TrainingBatchWindows slowest{};
  /// Distinct placement vectors measured during the search.
  std::size_t candidates{};
};

/// Measures up to sixteen distinct splits, requiring over five percent improvement in every
/// slowest-rank window to replace a feasible choice.
[[nodiscard]] TrainingBatchAdmission search_training_batches(
    const TrainRequest&, const TrainingBatchPartition& initial,
    std::function_ref<TrainingBatchMeasurement(const TrainRequest&, const TrainingBatchPartition&)>
        measure);
/// Builds one warmup and three scored attempts by cycling complete admitted draws, rejecting
/// missing or partial schedules.
[[nodiscard]] std::shared_ptr<const TrainingEpochDraws> batch_trial_draws(const TrainingEpochDraws&,
                                                                          std::size_t batch);

/// Measures a single rank's participation in an isolated concurrent placement trial.
class TrainingBatchTrial final {
public:
  /// Borrows matching request and rank group, clears allocator cache and samples synchronized
  /// baseline occupancy.
  TrainingBatchTrial(const TrainRequest&, const DistributedContext&);
  /// Runs one warmup and three drained attempts once, invoking auxiliary work only after warmup
  /// outside the timed windows.
  void measure(std::function_ref<void()> attempt, std::function_ref<void()> after_warmup);
  /// Marks local lane readiness on the optimizer stream before joining the final cross-rank
  /// gradient handoff.
  void local_ready();
  /// Records positive worker capacity and transient allocator demand while all ranks retain their
  /// trial resources.
  void finish(int workers);
  /// Combines finished rank measurements into a card-aware grant and checks the supplied monotonic
  /// deadline.
  [[nodiscard]] TrainingBatchMeasurement result(
      std::chrono::steady_clock::time_point deadline) const;

private:
  /// Samples occupied device bytes and rejects changing total card capacity.
  void sample_memory();
  /// Borrowed candidate request supplying device and reserve settings throughout calibration.
  const TrainRequest& request_;
  /// Borrowed rank group for synchronized windows and final measurement exchange.
  const DistributedContext& group_;
  /// Local wall-clock seconds including stream drainage for each scored attempt.
  TrainingBatchWindows elapsed_{};
  /// Local CUDA seconds through the readiness mark for each scored attempt.
  TrainingBatchWindows input_and_compute_{};
  /// Event recorded on the optimizer stream before invoking an attempt.
  at::cuda::CUDAEvent start_{cudaEventDefault};
  /// Event recorded after local lanes join and before final gradient handoff.
  at::cuda::CUDAEvent ready_{cudaEventDefault};
  /// Confirms that the current attempt supplied a local readiness mark.
  bool marked_{};
  /// Occupied device bytes after releasing cached storage and before trial allocation.
  std::uint64_t baseline_{};
  /// Largest sampled physical usage in bytes during the trial.
  std::uint64_t physical_peak_{};
  /// Total device capacity in bytes required to stay stable across samples.
  std::uint64_t physical_total_{};
  /// Excess peak over current reserved allocator bytes added to joint demand.
  std::uint64_t transient_peak_{};
  /// Positive worker budget recorded at trial completion.
  int workers_{};
};

/// Preserves generator states across trials and stops proposing splits when any rank reaches its
/// 60-second search budget.
[[nodiscard]] TrainingBatchAdmission calibrate_training_batches(
    const TrainRequest&, const TrainingBatchPartition& initial, const DistributedContext&,
    std::function_ref<void(const TrainRequest&, const TrainingBatchPartition&, TrainingBatchTrial&)>
        run);
/// Checks byte demand against free capacity after reserve, crediting only the cohort's already
/// resident portion.
[[nodiscard]] bool training_memory_fits(std::uint64_t used, std::uint64_t total,
                                        std::uint64_t reserve, std::uint64_t demand,
                                        std::uint64_t resident = 0) noexcept;
/// Returns current CUDA caching allocator reservation in bytes and rejects negative accounting.
[[nodiscard]] std::uint64_t training_allocator_residency(int device);
/// Checks incremental demand against current free bytes and required reserves, crediting allocator
/// growth since the baseline.
void require_training_memory_grant(const TrainRequest&, const DistributedContext&,
                                   const TrainingBatchGrant&, std::uint64_t baseline_reserved);
}  // namespace detail
}  // namespace mmltk::backend::models::rfdetr
