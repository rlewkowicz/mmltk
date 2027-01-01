#include "backend/ml/cuda/torch_cuda_utils.h"
#include "training_metrics.h"
#include "training_observation.h"
#include <ATen/core/CachingHostAllocator.h>
#include <c10/cuda/CUDACachingAllocator.h>
#include "backend/ml/cuda/numa_host_tensor.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "pch_std.h"

namespace mmltk::backend::models::rfdetr {
/// Selects CUDA stream, device and NUMA host tensor utilities for metric collection.
namespace torch_cuda = mmltk::backend::ml::cuda;

TrainingWindowSampler::Counters TrainingWindowSampler::counters() const {
  // CLEANUP-IGNORE: Allocation deltas and memory peaks sample distinct times and fields through the same allocator query.
  const auto stats =
      c10::cuda::CUDACachingAllocator::getDeviceStats(torch_cuda::checked_device_index(device_));
  const auto index = static_cast<std::size_t>(c10::CachingAllocator::StatType::AGGREGATE);
  const auto pinned = at::getHostAllocator(at::kCUDA)->get_stats();
  return {stats.allocation[index].allocated, stats.segment[index].allocated,
          pinned.active_requests.allocated, pinned.num_host_alloc};
}

void TrainingWindowSampler::drain() const {
  torch_cuda::getCurrentCUDAStream(torch_cuda::checked_device_index(device_)).synchronize();
}

TrainingWindowSampler::TrainingWindowSampler(int device, TrainingRunObservation& sink)
    : device_(device), sink_(sink) {
  c10::cuda::CUDACachingAllocator::resetPeakStats(torch_cuda::checked_device_index(device_));
  sample_memory();
}

void TrainingWindowSampler::sample_memory() {
  std::size_t free{}, total{};
  if (cudaMemGetInfo(&free, &total) == cudaSuccess)
    sink_.sampled_card_used_bytes =
        std::max<std::uint64_t>(sink_.sampled_card_used_bytes, total - free);
  const auto stats =
      c10::cuda::CUDACachingAllocator::getDeviceStats(torch_cuda::checked_device_index(device_));
  const auto index = static_cast<std::size_t>(c10::CachingAllocator::StatType::AGGREGATE);
  sink_.allocator_reserved_peak_bytes = std::max<std::uint64_t>(sink_.allocator_reserved_peak_bytes,
                                                                stats.reserved_bytes[index].peak);
}

void TrainingWindowSampler::start_epoch() {
  first_ = sink_.attempts;
  images_ = sink_.images;
  updates_ = sink_.successful_updates;
  epoch_ = std::chrono::steady_clock::now();
}

void TrainingWindowSampler::start_attempt() {
  if (sink_.attempts < TrainingRunObservation::warmup ||
      started_ != std::chrono::steady_clock::time_point{})
    return;
  drain();
  before_ = counters();
  started_ = std::chrono::steady_clock::now();
  sink_.warm_intervals.push_back({.first_attempt = sink_.attempts});
}

void TrainingWindowSampler::complete_attempt(std::uint64_t images, bool successful) {
  ++sink_.attempts;
  sink_.successful_updates += successful;
  sink_.images += images;
  if (sink_.attempts == 1) {
    drain();
    sink_.first_attempt_seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - epoch_).count();
    sample_memory();
  }
  if (started_ == std::chrono::steady_clock::time_point{})
    return;
  auto& interval = sink_.warm_intervals.back();
  interval.images += images;
  interval.updates += successful;
}

void TrainingWindowSampler::finish_epoch() {
  /// Selects steady clock and nanosecond conversions for epoch and warm interval timestamps.
  using namespace std::chrono;
  drain();
  const auto ns = [](steady_clock::time_point stamp) {
    return duration_cast<nanoseconds>(stamp.time_since_epoch()).count();
  };
  const auto finished = ns(steady_clock::now());
  sink_.epochs.push_back({first_, sink_.attempts, sink_.images - images_,
                          sink_.successful_updates - updates_, ns(epoch_), finished});
  sample_memory();
  if (started_ == steady_clock::time_point{})
    return;
  auto& interval = sink_.warm_intervals.back();
  interval.past_attempt = sink_.attempts;
  interval.start_ns = ns(started_);
  interval.finish_ns = finished;
  const auto end = counters();
  sink_.warm_allocations += end.requests - before_.requests;
  sink_.warm_segments += end.segments - before_.segments;
  sink_.warm_pinned_requests += end.pinned_requests - before_.pinned_requests;
  sink_.warm_pinned_blocks += end.pinned_blocks - before_.pinned_blocks;
  started_ = {};
}

/// Owns the device reduction packet, running epoch values and pinned readback for settled training
/// decisions.
struct TrainingMetricHandoff::Impl {
  /// Captures the current stream on the selected device and binds collective work to that device.
  explicit Impl(int device_id)
      : device_id_(device_id),
        launch_(torch_cuda::getCurrentCUDAStream(torch_cuda::checked_device_index(device_id))),
        work_(device_id) {}

  /// Allocates float32 device and pinned readback storage and resets epoch totals.
  void initialize() {
    const auto device_options = torch::TensorOptions()
                                    .dtype(torch::kFloat32)
                                    .device(mmltk::backend::ml::cuda::cuda_device(device_id_));
    device_values_ = torch::empty({Readback::size}, device_options);
    readback_controls_ = device_values_.narrow(0, Readback::controls, ControlPacket::size);
    reset_epoch();
    scalar_values_ =
        torch::empty({static_cast<int64_t>(TrainingScalarPacket::size)}, device_options);
    unavailable_ = torch::zeros({}, device_options);
    host_values_ = torch_cuda::numa_empty({Readback::size}, torch::kFloat32, device_id_);
  }

  /// Settles collective work and the captured stream, returning a CUDA error if completion cannot
  /// be proven.
  cudaError_t retire() noexcept {
    if (failure_ != cudaSuccess || work_.retire() != cudaSuccess)
      return cudaErrorUnknown;
    try {
      launch_.synchronize();
      return cudaSuccess;
    } catch (...) {
      return cudaErrorUnknown;
    }
  }

  /// Rejects reuse after a failed readback or uncertain collective completion.
  void check() const {
    if (failure_ != cudaSuccess || work_.uncertain())
      throw std::runtime_error("training metrics cannot reuse unproved device work");
  }

  /// Clears device and host epoch state and initializes the loss status to finite.
  void reset_epoch() {
    check();
    device_values_.zero_();
    ControlPacket::select<^^Controls::loss_status>(readback_controls_, 0).fill_(1.0f);
    epoch_state_ = {};
  }

  /// Rebuilds device float32 accumulators from saved sums, representing missing metrics by NaN.
  void restore_epoch(const TrainingEpochMetricState& state) {
    reset_epoch();
    if (!state.microbatches)
      return;
    host_values_.zero_();
    auto* values = host_values_.data_ptr<float>();
    const Losses epoch{.loss = static_cast<float>(state.loss_sum),
                       .class_loss = static_cast<float>(state.class_loss_sum),
                       .box_loss = static_cast<float>(state.box_loss_sum)};
    LossPacket::visit([&]<auto Member, std::size_t Index>() {
      values[Readback::epoch_losses + Index] = epoch.*Member;
    });
    values[Readback::controls + ControlPacket::index<^^Controls::loss_status>()] = 1.0f;
    TrainingScalarPacket::visit([&]<auto Member, std::size_t Index>() {
      values[Readback::scalar_sums + Index] = static_cast<float>(
          (state.scalar_sums.*Member).value_or(std::numeric_limits<double>::quiet_NaN()));
    });
    device_values_.copy_(host_values_, false);
    epoch_state_ = state;
  }

  /// Borrows the latest host epoch totals after reset, restoration or settled readback.
  const TrainingEpochMetricState& state() const noexcept { return epoch_state_; }

  /// Reserves and clears a bounded reduction view sized to the logical contribution count, checking
  /// extent overflow.
  void begin_attempt(std::size_t contributions) {
    check();
    constexpr auto maximum_rows =
        (std::numeric_limits<std::int64_t>::max() - Reduction::statistics) / Reduction::row_size;
    if (contributions > static_cast<std::size_t>(maximum_rows))
      throw std::overflow_error("training metric contribution extent overflow");
    const auto rows = static_cast<std::int64_t>(contributions);
    if (!statistics_.defined() || statistics_.size(0) != rows) {
      const auto statistics_size = rows * Reduction::row_size;
      const auto size = Reduction::statistics + statistics_size;
      if (!reduction_storage_.defined() || reduction_storage_.numel() < size)
        reduction_storage_ = torch::empty({size}, device_values_.options());
      reduction_values_ = reduction_storage_.narrow(0, 0, size);
      control_ = reduction_values_.narrow(0, Reduction::controls, ControlPacket::size);
      attempt_losses_ = reduction_values_.narrow(0, Reduction::losses, LossPacket::size);
      scalar_sums_ =
          reduction_values_.narrow(0, Reduction::scalar_sums, TrainingScalarPacket::size);
      availability_ =
          reduction_values_.narrow(0, Reduction::availability, TrainingScalarPacket::size);
      statistics_ = reduction_values_.narrow(0, Reduction::statistics, statistics_size)
                        .view({rows, Reduction::row_size});
    }
    reduction_values_.zero_();
    contribution_ = 0;
  }

  /// Returns the next zero-based statistics row and throws on excess or unadmitted contributions.
  std::int64_t next_contribution() {
    if (!statistics_.defined() || contribution_ >= statistics_.size(0))
      throw std::logic_error("training metric contribution outside admitted attempt");
    return contribution_++;
  }

  /// Consumes an ordinal for an empty rank slice while preserving the zero statistics row.
  void accumulate_empty() { next_contribution(); }

  /// Accumulates losses and available scalar values and stores sufficient statistics in one logical
  /// row.
  void accumulate(const torch::Tensor& loss, const torch::Tensor& class_loss,
                  const torch::Tensor& box_loss, const TrainingScalarPacket::Tensors& scalars,
                  const DetectionStatisticsPacket::Tensors& statistics) {
    const auto row = next_contribution();
    for (std::size_t i = 0; i < TrainingScalarPacket::size; ++i)
      scalar_sources_[i] = scalars[i].defined() ? scalars[i] : unavailable_;
    at::stack_out(scalar_values_, scalar_sources_);
    scalar_sums_.add_(scalar_values_);
    for (std::size_t i = 0; i < TrainingScalarPacket::size; ++i)
      if (scalars[i].defined())
        availability_.select(0, i).fill_(1);
    for (std::size_t i = 0; i < statistics.size(); ++i)
      if (statistics[i].defined())
        statistics_.select(0, row).select(0, i).copy_(statistics[i].detach());
    const auto detached_loss = loss.detach();
    const auto detached_class_loss = class_loss.detach();
    const auto detached_box_loss = box_loss.detach();
    LossPacket::select<^^Losses::loss>(attempt_losses_, 0).add_(detached_loss);
    LossPacket::select<^^Losses::class_loss>(attempt_losses_, 0).add_(detached_class_loss);
    LossPacket::select<^^Losses::box_loss>(attempt_losses_, 0).add_(detached_box_loss);
    ControlPacket::select<^^Controls::loss_status>(control_, 0)
        .add_(torch::isfinite(detached_loss).logical_not().to(torch::kFloat32));
  }

  /// Checks complete admission, reduces controls and metrics together, computes global row ratios
  /// and settles the pinned result before returning.
  TrainingMetricSnapshot complete_step(const torch::Tensor& found_inf,
                                       int64_t attempt_micro_batches, int64_t epoch_micro_batches,
                                       const DistributedContext& distributed, bool stop_requested) {
    check();
    if (!statistics_.defined() || contribution_ != statistics_.size(0) ||
        contribution_ != attempt_micro_batches)
      throw std::logic_error("incomplete training metric contributions");
    ControlPacket::select<^^Controls::found_inf>(control_, 0).copy_(found_inf);
    // A stop on any rank ends admission at this same settled attempt. Use the
    // existing decision packet, without an extra collective or host round trip.
    if (stop_requested)
      ControlPacket::select<^^Controls::stop_requested>(control_, 0).fill_(1);
    // All controls, sums, availability flags and per-microbatch sufficient
    // statistics use the same FP32 SUM. Keep row ratios after this single SUM.
    if (distributed.enabled)
      work_.join(work_.all_reduce(distributed, reduction_values_));
    readback_controls_.copy_(control_);
    ControlPacket::select<^^Controls::loss_status>(readback_controls_, 0).eq_(0);
    device_values_.narrow(0, Readback::epoch_losses, LossPacket::size).add_(attempt_losses_);
    device_values_.narrow(0, Readback::step_losses, LossPacket::size).copy_(attempt_losses_);
    const auto available = availability_.gt(0);
    // Each row is a global logical microbatch, including zero local slices.
    // Divide after rank SUM, then sum ratios before the temporal mean.
    const auto matched =
        DetectionStatisticsPacket::select<^^DetectionSufficientStatistics::matched_count>(
            statistics_, 1);
    const auto class_errors =
        DetectionStatisticsPacket::select<^^DetectionSufficientStatistics::class_error_sum>(
            statistics_, 1);
    const auto images =
        DetectionStatisticsPacket::select<^^DetectionSufficientStatistics::image_count>(statistics_,
                                                                                        1);
    const auto cardinality_errors =
        DetectionStatisticsPacket::select<^^DetectionSufficientStatistics::cardinality_error_sum>(
            statistics_, 1);
    TrainingScalarPacket::select<^^TrainingScalars::class_error>(scalar_sums_, 0)
        .copy_(torch::where(matched.gt(0), class_errors / matched.clamp_min(1), 100.0).sum());
    TrainingScalarPacket::select<^^TrainingScalars::cardinality_error>(scalar_sums_, 0)
        .copy_((cardinality_errors / images.clamp_min(1)).sum());
    device_values_.narrow(0, Readback::scalar_sums, TrainingScalarPacket::size)
        .add_(torch::where(available, scalar_sums_, std::numeric_limits<float>::quiet_NaN()));
    const auto* values = complete_values();
    const auto epoch = LossPacket::load(values + Readback::epoch_losses);
    const auto step = LossPacket::load(values + Readback::step_losses);
    const auto controls = ControlPacket::load(values + Readback::controls);
    const auto* scalars = values + Readback::scalar_sums;
    const double attempt_divisor = static_cast<double>(std::max<int64_t>(1, attempt_micro_batches));
    TrainingMetricSnapshot snapshot;
    snapshot.scalars =
        TrainingScalarPacket::project(scalars, static_cast<double>(epoch_micro_batches));
    snapshot.loss_sum = static_cast<double>(epoch.loss);
    snapshot.class_loss_sum = static_cast<double>(epoch.class_loss);
    snapshot.box_loss_sum = static_cast<double>(epoch.box_loss);
    snapshot.step_loss = static_cast<double>(step.loss) / attempt_divisor;
    snapshot.step_class_loss = static_cast<double>(step.class_loss) / attempt_divisor;
    snapshot.step_box_loss = static_cast<double>(step.box_loss) / attempt_divisor;
    snapshot.loss_finite = controls.loss_status != 0.0f;
    snapshot.gradients_finite = controls.found_inf == 0.0f;
    snapshot.stop_requested = controls.stop_requested != 0.0f;
    epoch_state_ = {static_cast<std::uint64_t>(epoch_micro_batches), snapshot.loss_sum,
                    snapshot.class_loss_sum, snapshot.box_loss_sum,
                    TrainingScalarPacket::project(scalars, 1)};
    ControlPacket::select<^^Controls::loss_status>(readback_controls_, 0).fill_(1.0f);
    ControlPacket::select<^^Controls::found_inf>(readback_controls_, 0).zero_();
    return snapshot;
  }

  /// Divides the stored epoch loss by its logical microbatch count or returns zero before the first
  /// draw.
  [[nodiscard]] double epoch_average() const {
    return epoch_state_.microbatches
               ? epoch_state_.loss_sum / static_cast<double>(epoch_state_.microbatches)
               : 0.0;
  }

private:
  /// Waits for physical completion of the pinned copy and permanently marks the pipeline failed on
  /// error.
  const float* complete_values() {
    try {
      host_values_.copy_(device_values_, true);
      // This event settles the complete metric pipeline, including its pinned
      // host destination. A stream join alone never makes that storage reclaimable.
      work_.settle();
      return host_values_.data_ptr<float>();
    } catch (...) {
      failure_ = cudaErrorUnknown;
      throw;
    }
  }

  /// Retains host totals and available scalar sums for checkpointing.
  TrainingEpochMetricState epoch_state_;
  /// Selects the CUDA device used for both metrics and pinned allocation placement.
  int device_id_ = 0;
  /// Contains the compact float32 packet copied to the host after each attempt.
  torch::Tensor device_values_;
  /// Aliases loss, gradient and stop decision values in the readback packet.
  torch::Tensor readback_controls_;
  /// Keeps NUMA-local pinned storage alive through physical copy completion.
  torch::Tensor host_values_;
  /// Receives the dense stack of scalar contributions for the current draw.
  torch::Tensor scalar_values_;
  /// Provides a device zero for missing scalar inputs while availability remains separate.
  torch::Tensor unavailable_;
  /// Retains device allocation capacity for attempts with changing contribution counts.
  torch::Tensor reduction_storage_;
  /// Views the active contiguous packet used to sum all ranks' controls, losses and statistics
  /// together.
  torch::Tensor reduction_values_;
  /// Accumulates nonfinite loss, gradient overflow and stop signals across contributors.
  torch::Tensor control_;
  /// Accumulates total, classification and box losses for this attempt.
  torch::Tensor attempt_losses_;
  /// Holds summed scalar metrics before adding them to running epoch totals.
  torch::Tensor scalar_sums_;
  /// Marks scalar fields supplied by at least one contributor after reduction.
  torch::Tensor availability_;
  /// Stores sufficient statistics in logical microbatch order for ratios computed after rank
  /// summation.
  torch::Tensor statistics_;
  /// Indexes the next available statistics row within the admitted attempt.
  std::int64_t contribution_ = 0;
  /// Retains scalar handles and zero substitutes for the next dense stack.
  TrainingScalarPacket::Tensors scalar_sources_;
  /// Identifies the captured CUDA stream synchronized during retirement.
  torch_cuda::TorchCudaStream launch_;
  /// Retains collective work and fences the entire metric readback pipeline.
  TrainingCollectiveWork work_;
  /// Blocks reuse after a failure to establish physical readback completion.
  cudaError_t failure_ = cudaSuccess;
};

TrainingMetricHandoff::TrainingMetricHandoff(int device_id)
    : impl_(std::make_shared<Impl>(device_id)) {
  try {
    impl_->initialize();
    // CLEANUP-IGNORE: Constructor rollback retires this metric pipeline; adjacent owner boilerplate settles different resources in other classes.
  } catch (...) {
    retire();
    throw;
  }
}

TrainingMetricHandoff::~TrainingMetricHandoff() {
  retire();
}

void TrainingMetricHandoff::retire() noexcept {
  if (!impl_)
    return;
  const auto status = impl_->retire();
  retirement_.ReleaseOrQuarantine(std::move(impl_), status);
}

void TrainingMetricHandoff::reset_epoch() {
  impl_->reset_epoch();
}

void TrainingMetricHandoff::restore_epoch(const TrainingEpochMetricState& state) {
  impl_->restore_epoch(state);
}

const TrainingEpochMetricState& TrainingMetricHandoff::state() const {
  return impl_->state();
}

void TrainingMetricHandoff::begin_attempt(std::size_t contributions) {
  impl_->begin_attempt(contributions);
}

void TrainingMetricHandoff::accumulate_empty() {
  impl_->accumulate_empty();
}

void TrainingMetricHandoff::accumulate(const torch::Tensor& loss, const torch::Tensor& class_loss,
                                       const torch::Tensor& box_loss,
                                       const TrainingScalarPacket::Tensors& scalars,
                                       const DetectionStatisticsPacket::Tensors& statistics) {
  impl_->accumulate(loss, class_loss, box_loss, scalars, statistics);
}

TrainingMetricSnapshot TrainingMetricHandoff::complete_step(const torch::Tensor& found_inf,
                                                            int64_t attempt_micro_batches,
                                                            int64_t epoch_micro_batches,
                                                            const DistributedContext& distributed,
                                                            bool stop_requested) {
  return impl_->complete_step(found_inf, attempt_micro_batches, epoch_micro_batches, distributed,
                              stop_requested);
}

double TrainingMetricHandoff::epoch_average() const {
  return impl_->epoch_average();
}
}  // namespace mmltk::backend::models::rfdetr
