#pragma once
#include "backend/models/rfdetr/core/supervision/criterion_terms.h"
#include "backend/models/rfdetr/core/detection_statistics.h"
#include "training_schedule.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include <numeric>
#include <optional>
#include "backend/models/rfdetr/core/model.h"
#include "backend/models/rfdetr/training/detail/training_scalar_packet.h"
#include <cuda_runtime_api.h>
#include <torch/types.h>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <future>
#include <memory>
#include <stdexcept>
#include <utility>
#include <vector>
#include "backend/models/rfdetr/core/detection_types.h"
#include "backend/models/rfdetr/contract/train_recipe.h"

namespace mmltk::backend::models::rfdetr {
struct DistributedContext;

namespace testsupport {
struct TrainingDistributedTestAccess;
}

/// Coordinates target-count normalization across concurrent training lanes and distributed ranks
/// for each optimizer attempt.
class TrainingTargetCounts final {
public:
  /// Requires positive physical lane capacity for scalar storage and positive logical contribution
  /// capacity for collective work.
  TrainingTargetCounts(std::size_t lanes, std::size_t contributions, int device_id,
                       const DistributedContext& distributed);
  /// Settles remaining CUDA work and retains the state in quarantine if retirement fails.
  ~TrainingTargetCounts() noexcept;
  /// Prevents duplicate ownership of pending count reductions.
  TrainingTargetCounts(const TrainingTargetCounts&) = delete;
  /// Protects a live count coordinator from copy assignment.
  TrainingTargetCounts& operator=(const TrainingTargetCounts&) = delete;
  /// Opens one attempt after the previous one has been finalized.
  void begin_attempt();
  /// Reserves a nonempty wave within lane and remaining contribution capacity after the previous
  /// wave drains.
  void begin_wave(std::size_t slots);
  /// Supplies a nonnegative local count once per lane, including zero for an empty draw.
  void publish(std::size_t lane, std::int64_t target_count);
  /// Resolves counts in logical order, using one scalar reduction per distributed microbatch.
  void resolve();
  /// Returns a device float normalizer after ordering a single lane’s consumer stream behind its
  /// resolved count.
  [[nodiscard]] DeviceLossNormalizer consume(std::size_t lane, cudaStream_t stream);
  /// Closes a fully resolved wave after CPU workers have queued their reads.
  void end_wave();
  /// Orders all count work on the current numerical handoff stream once every planned contribution
  /// has been admitted.
  void finish_attempt();
  /// Requires physical handoff completion and releases the attempt without waiting, throwing if
  /// completion is premature.
  void finalize_attempt();
  /// Propagates the first failure to waiting workers and aborts distributed communication.
  void fail(std::exception_ptr failure) noexcept;

private:
  friend struct testsupport::TrainingDistributedTestAccess;
  /// Settles collective, publisher and remaining consumer streams before releasing or quarantining
  /// shared state.
  void retire() noexcept;
  struct State;
  /// Reserves terminal custody for device state that cannot be safely released.
  mmltk::frameworks::gpu::ReservedCudaRetirement retirement_;
  /// Shares the count storage and synchronization state until retirement has settled.
  std::shared_ptr<State> state_;
};

/// Collects concurrent training results in admission order and propagates failures after draining
/// workers.
template <class Result>
class ParallelTrainingWave final {
public:
  /// Reserves lane positions and starts a count wave within the supplied coordinator’s already open
  /// attempt.
  ParallelTrainingWave(const std::size_t lane_count,
                       std::shared_ptr<TrainingTargetCounts> counts = {})
      : normalizer_(std::move(counts)) {
    slots_.reserve(lane_count);
    if (normalizer_)
      normalizer_->begin_wave(lane_count);
  }

  /// Cancels an unsettled wave, signals the count coordinator and drains all remaining futures.
  ~ParallelTrainingWave() noexcept {
    if (!settled_) {
      fail(std::make_exception_ptr(
          std::runtime_error("RF-DETR parallel training wave was cancelled")));
      drain();
    }
  }

  /// Keeps ownership of future settlement exclusive to this wave.
  ParallelTrainingWave(const ParallelTrainingWave&) = delete;
  /// Prevents assignment from discarding unsettled worker results.
  ParallelTrainingWave& operator=(const ParallelTrainingWave&) = delete;

  /// Borrows the optional shared coordinator used by workers to publish and consume counts.
  [[nodiscard]] const std::shared_ptr<TrainingTargetCounts>& normalizer() const noexcept {
    return normalizer_;
  }

  /// Takes a valid worker future for the next logical position and rejects an empty future.
  void add(std::future<Result> future) {
    if (!future.valid())
      throw std::logic_error("missing RF-DETR training lane future");
    slots_.emplace_back().future = std::move(future);
  }

  /// Publishes zero immediately while preserving an empty statistics row at the same ordinal across
  /// ranks.
  void add_empty() {
    if (normalizer_)
      normalizer_->publish(slots_.size(), 0);
    slots_.emplace_back();
  }

  /// Resolves any shared target counts and records that settlement may skip this phase.
  void resolve_counts() {
    if (normalizer_)
      normalizer_->resolve();
    counts_resolved_ = true;
  }

  /// Drains all workers before delivering ordered optional results and closing counts, rethrowing
  /// the first recorded failure.
  template <class Consumer>
  void settle(Consumer&& consume) {
    try {
      if (!counts_resolved_)
        resolve_counts();
    } catch (...) {
      fail(std::current_exception());
    }
    drain();
    settled_ = true;
    if (failure_) {
      std::rethrow_exception(failure_);
    }
    try {
      for (auto& slot : slots_) {
        consume(slot.result);
      }
      if (normalizer_)
        normalizer_->end_wave();
    } catch (...) {
      fail(std::current_exception());
      std::rethrow_exception(failure_);
    }
  }

private:
  /// Remembers the earliest error and forwards it to unblock count participants.
  void fail(std::exception_ptr failure) noexcept {
    if (!failure_) {
      failure_ = std::move(failure);
    }
    if (normalizer_) {
      normalizer_->fail(failure_);
    }
  }

  /// Preserves a logical draw position even when the local rank has no images.
  struct Slot {
    /// Owns the pending worker result for a nonempty local draw.
    std::future<Result> future;
    /// Retains the completed value or an empty marker for a skipped draw.
    std::optional<Result> result;
  };

  /// Collects valid futures and records failures without abandoning later workers.
  void drain() noexcept {
    for (auto& slot : slots_) {
      if (!slot.future.valid())
        continue;
      try {
        slot.result.emplace(slot.future.get());
      } catch (...) {
        fail(std::current_exception());
      }
    }
  }

  /// Shares count coordination with workers throughout wave settlement.
  std::shared_ptr<TrainingTargetCounts> normalizer_;
  /// Keeps results in submission order independently of worker completion order.
  std::vector<Slot> slots_;
  /// Retains the first error encountered during resolution, collection or consumption.
  std::exception_ptr failure_;
  /// Prevents destructor cancellation after all workers have been collected.
  bool settled_ = false;
  /// Tracks whether count resolution has already completed before settlement.
  bool counts_resolved_ = false;
};

/// Applies dynamic loss scaling and checks device gradients for nonfinite values before stepping.
class GradScaler {
public:
  /// Sets the default initial multiplier to 65,536.
  static constexpr float kInitialScale = 65536.0f;
  /// Sets the default growth interval to 2,000 consecutive finite updates.
  static constexpr int kGrowthInterval = 2000;
  /// Retains the supplied initial multiplier, growth and backoff factors and growth interval.
  explicit GradScaler(bool enabled, float init_scale = kInitialScale, float growth_factor = 2.0f,
                      float backoff_factor = 0.5f, int growth_interval = kGrowthInterval);
  /// Multiplies the loss by the current scale when enabled and returns the original tensor
  /// otherwise.
  torch::Tensor scale(const torch::Tensor& loss);

  /// Unscales defined gradients in place and returns a reusable device failure flag, requiring at
  /// least one optimizer parameter.
  template <typename OptimizerLike>
  torch::Tensor check_and_unscale_(OptimizerLike& optimizer) {
    gradient_scratch_.clear();
    gradient_scratch_.reserve(optimizer.parameters().size());
    for (auto& param : optimizer.parameters()) {
      if (!param.grad().defined()) {
        continue;
      }
      gradient_scratch_.push_back(param.mutable_grad());
    }
    const auto& parameters = optimizer.parameters();
    if (parameters.empty()) {
      throw std::runtime_error("gradient finite check requires optimizer parameters");
    }
    const auto result =
        check_and_unscale_gradients_(gradient_scratch_, parameters.front().device());
    gradient_scratch_.clear();
    return result;
  }

  /// Checks and unscales reducer-owned tensors before usage projection without installing globally
  /// absent gradients on parameters.
  torch::Tensor check_and_unscale_gradients_(const std::vector<torch::Tensor>& gradients,
                                             const torch::Device& device);

  /// Calls the optimizer only when no nonfinite gradient was reported.
  template <typename OptimizerLike>
  void step(OptimizerLike& optimizer, bool found_inf) {
    if (!found_inf) {
      optimizer.step();
    }
  }

  /// Backs off on nonfinite gradients and accepts finite scale growth after the configured success
  /// interval when enabled.
  void update(bool found_inf);
  /// Reports whether loss multiplication and scale adaptation are active.
  [[nodiscard]] bool enabled() const noexcept;
  /// Returns the stored multiplier for checkpointing or loss normalization.
  [[nodiscard]] float current_scale() const noexcept;
  /// Counts finite updates since the last growth attempt or backoff.
  [[nodiscard]] int growth_tracker() const noexcept;
  /// Restores the supplied scale and clamps negative growth counts to zero when scaling is enabled.
  void load_state(float scale, int growth_tracker) noexcept;

private:
  /// Creates float32 check and reciprocal-scale scalars when the target device changes.
  void ensure_device_state(const torch::Device& device);
  /// Controls dynamic scaling while leaving nonfinite checking available even when disabled.
  bool enabled_;
  /// Stores the multiplier used before backpropagation and inverted during gradient checking.
  float scale_;
  /// Multiplies the current scale at a successful growth opportunity.
  float growth_factor_;
  /// Multiplies the current scale after a nonfinite result.
  float backoff_factor_;
  /// Specifies how many consecutive finite updates trigger a growth attempt.
  int growth_interval_;
  /// Holds progress toward the next scale growth attempt.
  int growth_tracker_ = 0;
  /// Stores the reusable device flag overwritten on every gradient check.
  torch::Tensor found_inf_device_;
  /// Supplies the current reciprocal multiplier or one for unscaled gradients.
  torch::Tensor inverse_scale_device_;
  /// Reuses handles to defined gradients during optimizer-wide checks.
  std::vector<torch::Tensor> gradient_scratch_;
};
/// Selects ordinary or match-free assignment with independent denoising supervision.
enum class TrainingSupervisionRoute : std::uint8_t {
  /// Uses the ordinary detection criterion alone.
  Hungarian,
  /// Uses model-provided match-free loss without denoising.
  MatchFree,
  /// Adds model-provided denoising terms to ordinary detection loss.
  HungarianDenoising,
  /// Includes denoising in the model’s match-free loss.
  MatchFreeDenoising,
};

/// Combines the configured assignment strategy and denoising switch into one loss route.
[[nodiscard]] inline TrainingSupervisionRoute supervision_route(
    const TrainingSupervisionConfig& config) noexcept {
  const bool match_free = config.assignment == TrainAssignmentKind::MatchFree;
  const bool denoising = config.denoising.enabled;
  if (match_free && denoising)
    return TrainingSupervisionRoute::MatchFreeDenoising;
  if (match_free)
    return TrainingSupervisionRoute::MatchFree;
  if (denoising)
    return TrainingSupervisionRoute::HungarianDenoising;
  return TrainingSupervisionRoute::Hungarian;
}

/// Reports whether training requires supervision beyond the ordinary Hungarian criterion.
[[nodiscard]] inline bool route_is_active(const TrainingSupervisionRoute route) noexcept {
  return route != TrainingSupervisionRoute::Hungarian;
}

/// Tests whether the model computes match-free terms instead of ordinary detection matching.
[[nodiscard]] inline bool route_uses_match_free(const TrainingSupervisionRoute route) noexcept {
  return route == TrainingSupervisionRoute::MatchFree ||
         route == TrainingSupervisionRoute::MatchFreeDenoising;
}

/// Reports whether denoising terms contribute to the selected route.
[[nodiscard]] inline bool route_uses_denoising(const TrainingSupervisionRoute route) noexcept {
  return route == TrainingSupervisionRoute::HungarianDenoising ||
         route == TrainingSupervisionRoute::MatchFreeDenoising;
}

/// Pairs optional model timing calls across supervised training or criterion evaluation.
class SupervisionTimingLease final {
public:
  /// Selects the model timing interval covered by the lease.
  enum class Kind : std::uint8_t {
    /// Measures a complete supervised training step.
    Step,
    /// Measures only the criterion interval within supervised training.
    Criterion
  };

  /// Borrows the model and starts the selected timer when active.
  SupervisionTimingLease(NativeRfDetrModel& owner, const bool active, const Kind kind)
      : owner_(active ? &owner : nullptr), kind_(kind) {
    if (owner_ != nullptr) {
      begin();
    }
  }

  /// Attempts to end any open timing interval while suppressing destructor failures.
  ~SupervisionTimingLease() noexcept {
    if (owner_ != nullptr) {
      try {
        end();
      } catch (...) {
      }
    }
  }

  /// Keeps responsibility for ending the timing interval with one lease.
  SupervisionTimingLease(const SupervisionTimingLease&) = delete;
  /// Prevents replacing an open interval through assignment.
  SupervisionTimingLease& operator=(const SupervisionTimingLease&) = delete;

  /// Closes the timer explicitly and propagates any timing failure.
  void finish() {
    if (owner_ != nullptr) {
      end();
      owner_ = nullptr;
    }
  }

private:
  /// Starts either full-step or criterion timing on the borrowed model.
  void begin() {
    if (kind_ == Kind::Step) {
      owner_->begin_supervised_step_timing();
    } else {
      owner_->begin_criterion_timing();
    }
  }

  /// Ends the selected timing interval on the same model.
  void end() {
    if (kind_ == Kind::Step) {
      owner_->end_supervised_step_timing();
    } else {
      owner_->end_criterion_timing();
    }
  }

  /// Borrows the timing owner while active and becomes null after successful completion.
  NativeRfDetrModel* owner_;
  /// Identifies the matching pair of model timer operations.
  Kind kind_;
};

/// Sums the host-side instance counts across all prepared images using signed 64-bit arithmetic.
inline int64_t prepared_target_count(const PreparedTargets& targets) {
  return std::accumulate(targets.counts.begin(), targets.counts.end(), int64_t{0});
}

/// Carries the differentiable objective and route-specific observations for one training draw.
struct RoutedTrainingLoss {
  /// Holds the complete weighted objective used for backward propagation.
  torch::Tensor total;
  /// Reports classification loss including any separately added denoising classification term.
  torch::Tensor classification;
  /// Reports ordinary L1 where applicable plus box and generalized IoU contributions from model
  /// supervision.
  torch::Tensor box;
  /// Retains ordinary detection terms for Hungarian routes and remains empty for match-free
  /// assignment.
  CriterionResult ordinary_terms;
  /// Packs named loss metrics and weighted contributions for device-side collection.
  TrainingScalarPacket::Tensors scalars;
  /// Carries detection statistics collected by the ordinary criterion on Hungarian routes.
  DetectionStatisticsPacket::Tensors statistics{};
};

/// Returns the requested main criterion tensor or a scalar float32 zero on the supplied device.
torch::Tensor loss_value_or_zero(const CriterionResult&, const torch::Device&, CriterionTerm);
/// Projects ordinary main losses and weighted total and auxiliary values into the scalar packet.
TrainingScalarPacket::Tensors ordinary_scalar_tensors(const CriterionResult&, const torch::Tensor&,
                                                      const torch::Tensor&);
struct MaskLossObservation;
/// Computes the selected training objective, adding denoising when configured and collecting
/// optional mask observations on ordinary routes.
RoutedTrainingLoss compute_routed_training_loss(
    NativeRfDetrModel&, TrainingSupervisionRoute, const ModelOutputs&, const PreparedTargets&,
    const DeviceLossNormalizer&, const DetectionConfig&,
    std::vector<MaskLossObservation>* observation = nullptr);
}  // namespace mmltk::backend::models::rfdetr
