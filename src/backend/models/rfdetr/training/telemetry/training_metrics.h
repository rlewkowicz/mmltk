#pragma once
#include "backend/models/rfdetr/core/detection_statistics.h"
#include "backend/models/rfdetr/core/reflected_tensor_packet.h"
#include <chrono>
#include <memory>
#include <cstdint>
#include <cstddef>
#include <torch/types.h>
#include "backend/models/rfdetr/training/detail/training_scalar_packet.h"
#include "training_metric_state.h"
#include "backend/models/rfdetr/training/distributed/detail/training_distributed.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"

namespace mmltk::backend::models::rfdetr {
struct TrainingRunObservation;

/// Measures training attempts and successful updates on a steady clock, excluding evaluation, epoch
/// publication and calibration.
class TrainingWindowSampler final {
public:
  /// Borrows the run observation, resets peak allocator counters for the device and samples initial
  /// memory use.
  TrainingWindowSampler(int device, TrainingRunObservation& sink);
  /// Captures cumulative attempt, image and update counts and the epoch start time.
  void start_epoch();
  /// Opens one synchronized measurement window per epoch after the run’s warmup attempt threshold.
  void start_attempt();
  /// Counts processed images and successful updates separately and records synchronized
  /// first-attempt latency in seconds.
  void complete_attempt(std::uint64_t images, bool successful);
  /// Synchronizes the stream and records epoch timing plus any warm interval and allocator counter
  /// deltas.
  void finish_epoch();

private:
  /// Captures cumulative device and pinned host allocation activity at a window boundary.
  struct Counters final {
    /// Counts device allocation requests served by the CUDA caching allocator.
    std::int64_t requests;
    /// Counts new device memory segments obtained by the allocator.
    std::int64_t segments;
    /// Counts pinned host allocation requests served by the host allocator.
    std::int64_t pinned_requests;
    /// Counts underlying host allocations for pinned memory.
    std::int64_t pinned_blocks;
  };

  /// Samples aggregate device allocation and pinned host allocation counters.
  [[nodiscard]] Counters counters() const;
  /// Synchronizes the selected device’s current CUDA stream at a measurement boundary.
  void drain() const;
  /// Selects the CUDA allocator and stream observed by this sampler.
  int device_;
  /// Borrows the destination for timing, memory peaks and cumulative counts.
  TrainingRunObservation& sink_;
  /// Stores the initial allocator snapshot for subtracting warm interval deltas.
  Counters before_{};
  /// Updates sampled card bytes in use when available and the peak allocator reservation in bytes.
  void sample_memory();
  /// Marks the warm interval start or a default time point when no interval is open.
  std::chrono::steady_clock::time_point started_{};
  /// Stores the steady-clock origin of the current epoch.
  std::chrono::steady_clock::time_point epoch_{};
  /// Records the cumulative attempt position at epoch entry.
  std::uint64_t first_{};
  /// Captures the cumulative image count before this epoch.
  std::uint64_t images_{};
  /// Captures successful updates completed before this epoch.
  std::uint64_t updates_{};
};

/// Reports settled epoch sums, attempt means and synchronized training decisions.
struct TrainingMetricSnapshot {
  /// Accumulates total objective values across epoch microbatches.
  double loss_sum = 0.0;
  /// Accumulates classification loss across epoch microbatches.
  double class_loss_sum = 0.0;
  /// Accumulates box loss across epoch microbatches.
  double box_loss_sum = 0.0;
  /// Reports mean total loss per logical microbatch in the completed attempt.
  double step_loss = 0.0;
  /// Reports mean classification loss per logical microbatch in this attempt.
  double step_class_loss = 0.0;
  /// Reports mean box loss per logical microbatch in this attempt.
  double step_box_loss = 0.0;
  /// Holds available scalar means across the epoch so far.
  TrainingScalars scalars;
  /// Indicates that no contributing total loss was reported nonfinite.
  bool loss_finite = true;
  /// Indicates that no participating rank reported a nonfinite gradient.
  bool gradients_finite = true;
  /// Requests stopping at the settled attempt if any participating rank requested it.
  bool stop_requested = false;
};

/// Reduces per-draw training metrics and decision flags into a single physically settled host
/// snapshot.
class TrainingMetricHandoff final {
public:
  /// Creates device and NUMA-local staging on the requested CUDA device and retires partial
  /// allocations on failure.
  explicit TrainingMetricHandoff(int device_id);
  /// Settles metric work before release and quarantines storage whose completion cannot be proven.
  ~TrainingMetricHandoff();
  /// Prevents copying the device and pinned readback owner.
  TrainingMetricHandoff(const TrainingMetricHandoff&) = delete;
  /// Prevents assignment from discarding pending metric work.
  TrainingMetricHandoff& operator=(const TrainingMetricHandoff&) = delete;
  /// Clears running sums and finite status for a fresh epoch after checking reuse safety.
  void reset_epoch();
  /// Restores saved logical draw counts and sums to the host and device accumulators.
  void restore_epoch(const TrainingEpochMetricState&);
  /// Borrows the latest settled epoch state for continuation capture.
  [[nodiscard]] const TrainingEpochMetricState& state() const;
  /// Reserves one statistics row per logical microbatch and resets per-attempt counters and sums.
  void begin_attempt(std::size_t contributions);
  /// Advances one logical row for a rank with no local images.
  void accumulate_empty();
  /// Adds loss and scalar observations for one logical draw with optional detection statistics.
  void accumulate(const torch::Tensor& loss, const torch::Tensor& class_loss,
                  const torch::Tensor& box_loss, const TrainingScalarPacket::Tensors& scalars,
                  const DetectionStatisticsPacket::Tensors& statistics = {});
  /// Requires all expected rows, reduces rank decisions and statistics together and waits for host
  /// visibility before returning.
  TrainingMetricSnapshot complete_step(const torch::Tensor& found_inf,
                                       int64_t attempt_micro_batches, int64_t epoch_micro_batches,
                                       const DistributedContext& distributed = {},
                                       bool stop_requested = false);
  /// Returns total epoch loss per consumed microbatch or zero for an empty epoch.
  [[nodiscard]] double epoch_average() const;

private:
  friend struct testsupport::TrainingDistributedTestAccess;

  /// Carries the three float32 decisions reduced with the loss packet.
  struct Controls final {
    /// Counts nonfinite losses during summation and becomes a finite flag for host readback.
    float loss_status;
    /// Signals nonfinite gradients when any rank contributes a nonzero flag.
    float found_inf;
    /// Signals a synchronized stop when any rank contributes a request.
    float stop_requested;
  };

  /// Groups the three loss sums shared by the reduction and readback layouts.
  struct Losses final {
    /// Accumulates the complete training objective.
    float loss;
    /// Accumulates the classification component for reporting.
    float class_loss;
    /// Accumulates the route-specific box component for reporting.
    float box_loss;
  };

  /// Derives decision offsets and scalar access from the declared control fields.
  using ControlPacket = ReflectedTensorPacket<Controls>;
  /// Derives accumulation and readback order from the declared loss fields.
  using LossPacket = ReflectedTensorPacket<Losses>;

  /// Defines float-element offsets into one contiguous sum packet shared across ranks.
  struct Reduction final {
    /// Starts the decision fields at the beginning of the reduction packet.
    static constexpr std::int64_t controls = 0;
    /// Locates attempt loss totals immediately after the decision fields.
    static constexpr std::int64_t losses = controls + ControlPacket::size;
    /// Locates the aggregate training scalar values following the losses.
    static constexpr std::int64_t scalar_sums = losses + LossPacket::size;
    /// Locates per-scalar presence indicators after the scalar totals.
    static constexpr std::int64_t availability = scalar_sums + TrainingScalarPacket::size;
    /// Starts the variable-length array of logical microbatch statistics.
    static constexpr std::int64_t statistics = availability + TrainingScalarPacket::size;
    /// Counts float32 sufficient statistics in each logical microbatch row.
    static constexpr std::int64_t row_size = DetectionStatisticsPacket::size;
  };

  /// Defines the compact host transfer layout in float32 elements.
  struct Readback final {
    /// Places accumulated epoch loss totals first in the host packet.
    static constexpr std::int64_t epoch_losses = 0;
    /// Locates the latest attempt totals after the epoch sums.
    static constexpr std::int64_t step_losses = epoch_losses + LossPacket::size;
    /// Locates reduced decision flags following both loss blocks.
    static constexpr std::int64_t controls = step_losses + LossPacket::size;
    /// Locates the running scalar totals after the decision fields.
    static constexpr std::int64_t scalar_sums = controls + ControlPacket::size;
    /// Counts all float32 elements required for one complete readback.
    static constexpr std::int64_t size = scalar_sums + TrainingScalarPacket::size;
  };

  /// Releases settled pipeline state or transfers it to terminal custody after CUDA failure.
  void retire() noexcept;
  struct Impl;
  /// Reserves custody for metric storage that cannot be safely reclaimed.
  mmltk::frameworks::gpu::ReservedCudaRetirement retirement_;
  /// Shares the complete allocation and stream state with terminal retirement when required.
  std::shared_ptr<Impl> impl_;
};
}  // namespace mmltk::backend::models::rfdetr
