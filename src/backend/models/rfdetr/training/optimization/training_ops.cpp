#include "backend/models/rfdetr/core/detection_ops.h"
#include "backend/models/rfdetr/core/detection/detail/detection_sampling.h"
#include <torch/torch.h>
#include "pch_std.h"
#include <ATen/cuda/CUDAContext.h>
#include "backend/models/rfdetr/contract/train_recipe.h"
#include "frameworks/gpu/cuda/cuda_device_scope.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include <torch/types.h>
#include <torch/serialize.h>
#include "backend/ml/cuda/torch_cuda_utils.h"
#include "training_ops_private.h"
#include "distributed/detail/training_distributed.h"
#include <ATen/cuda/CUDAEvent.h>

namespace mmltk::backend::models::rfdetr {
/// Selects Torch CUDA stream guards and device helpers for count coordination.
namespace torch_cuda = mmltk::backend::ml::cuda;

/// Owns per-lane count storage, collective work and stream fences across a complete optimizer
/// attempt.
struct TrainingTargetCounts::State final {
  /// Requires positive lane and contribution capacities and allocates one device int64 scalar per
  /// physical lane.
  State(std::size_t capacity, std::size_t contributions, int device, const DistributedContext&);
  /// Opens a fresh contribution budget after the previous attempt has finalized and propagates
  /// prior failures.
  void begin_attempt();
  /// Admits bounded slots and orders scalar overwrites after previous conversions while retaining
  /// collective work across waves.
  void begin_wave(std::size_t);
  /// Accepts a single nonnegative target count per admitted lane and wakes the resolver.
  void publish(std::size_t, std::int64_t);
  /// Waits for counts in logical order, optionally reduces each across ranks and releases its
  /// consumer independently.
  void resolve();
  /// Waits for one resolved lane and enqueues conversion to a float32 normalizer on its sole
  /// consumer stream.
  DeviceLossNormalizer consume(std::size_t, cudaStream_t);
  /// Requires all admitted counts resolved before releasing wave slots for later admission.
  void end_wave();
  /// Fences all conversions and collectives on the current handoff stream after the complete
  /// contribution budget is used.
  void finish_attempt();
  /// Checks physical completion without waiting and reopens admission only after the recorded fence
  /// is complete.
  void finalize_attempt();
  /// Stores the first exception, wakes all waiting threads and aborts distributed work.
  void fail(std::exception_ptr) noexcept;
  /// Rethrows a stored failure while the caller holds the state lock.
  void rethrow_failure_locked() const;

  /// Orders scalar reuse on the launch stream after the specified prefix of recorded consumer
  /// reads.
  void join_consumers(std::size_t count) {
    for (std::size_t lane = 0; lane < count; ++lane) {
      if (!consumers_[lane])
        continue;
      consumed_[lane].block(launch_);
      consumers_[lane].reset();
    }
  }

  /// Captures the construction-time device stream for count publication and ordered collective
  /// submission.
  torch_cuda::TorchCudaStream launch_;
  /// Retains consumer stream handles until their scalar conversions have been joined.
  std::vector<std::optional<torch_cuda::TorchCudaStream>> consumers_;
  /// Guards publication, resolution, admission and shared failure state.
  std::mutex mutex_;
  /// Wakes count resolvers on publication and consumers on resolution, or both on failure.
  std::condition_variable condition_;
  /// Holds one local integer target tally per physical lane.
  std::vector<std::int64_t> host_counts_;
  /// Marks lanes that have supplied their count in this wave.
  std::vector<bool> published_;
  /// Stores reusable device int64 counts before conversion to float loss normalizers.
  torch::Tensor device_counts_;
  /// Preserves the first reported exception for all waiting and subsequent operations.
  std::exception_ptr failure_;
  /// Counts open wave positions, with zero indicating no admitted wave.
  std::size_t slots_ = 0;
  /// Fixes the logical microbatch budget for every optimizer attempt.
  const std::size_t contributions_;
  /// Counts slots admitted across all waves of the current attempt.
  std::size_t admitted_ = 0;
  /// Prevents overlap between attempts until finalization releases the current one.
  bool active_ = false;
  /// Marks completion of the stream handoff pending a physical completion check.
  bool finished_ = false;
  /// Identifies the CUDA device for count storage and stream selection.
  int device_id_ = -1;
  /// Retains rank communication state for count reduction and failure propagation.
  DistributedContext distributed_;
  /// Owns distributed scalar reductions through finalization when rank synchronization is enabled.
  std::optional<TrainingCollectiveWork> work_;
  /// Fences single-rank work and conversions for handoff without a collective.
  at::cuda::CUDAEvent local_completed_;
  /// Signals availability of each lane’s integer count to its consumer stream.
  std::vector<at::cuda::CUDAEvent> ready_;
  /// Signals when each lane has finished reading the integer count for conversion.
  std::vector<at::cuda::CUDAEvent> consumed_;
  /// Marks lanes whose publication and optional reduction have been enqueued for consumption.
  std::vector<bool> resolved_;
};

TrainingTargetCounts::State::State(const std::size_t capacity, const std::size_t contributions,
                                   const int device_id, const DistributedContext& distributed)
    : launch_(torch_cuda::getCurrentCUDAStream(torch_cuda::checked_device_index(device_id))),
      consumers_(capacity),
      host_counts_(capacity, 0),
      published_(capacity, false),
      contributions_(contributions),
      device_id_(device_id),
      distributed_(distributed),
      ready_(capacity),
      consumed_(capacity),
      resolved_(capacity, false) {
  if (!capacity || !contributions)
    throw std::invalid_argument("target count capacities must be positive");
  if (capacity > static_cast<std::size_t>(std::numeric_limits<std::int64_t>::max()))
    throw std::overflow_error("target count capacity overflow");
  if (distributed.enabled)
    work_.emplace(device_id, contributions);
  device_counts_ = torch::empty(
      {static_cast<std::int64_t>(capacity)},
      torch::TensorOptions().dtype(torch::kInt64).device(torch_cuda::cuda_device(device_id)));
}

void TrainingTargetCounts::State::begin_attempt() {
  std::lock_guard lock(mutex_);
  rethrow_failure_locked();
  if (active_)
    throw std::logic_error("target count attempt reused before finalization");
  admitted_ = 0;
  active_ = true;
}

void TrainingTargetCounts::State::begin_wave(std::size_t slots) {
  std::lock_guard lock(mutex_);
  rethrow_failure_locked();
  if (!active_ || finished_ || slots_)
    throw std::logic_error(
        "target count wave requires an open attempt and a drained previous wave");
  if (!slots || slots > host_counts_.size())
    throw std::invalid_argument("invalid count slot admission");
  if (slots > contributions_ - admitted_)
    throw std::logic_error("target count attempt capacity exhausted");
  // CPU consumers have queued their reads, but neither their conversions nor
  // the collectives need have physically completed. Retain Work through K and
  // order each scalar overwrite after its previous int64-to-float conversion.
  join_consumers(slots);
  slots_ = slots;
  admitted_ += slots;
  std::fill_n(published_.begin(), slots, false);
  std::fill_n(resolved_.begin(), slots, false);
}

void TrainingTargetCounts::State::publish(const std::size_t lane, const std::int64_t count) {
  std::lock_guard lock(mutex_);
  rethrow_failure_locked();
  if (lane >= slots_ || published_[lane] || count < 0)
    throw std::runtime_error("invalid logical target count publication");
  host_counts_[lane] = count;
  published_[lane] = true;
  condition_.notify_all();
}

void TrainingTargetCounts::State::resolve() {
  {
    std::lock_guard lock(mutex_);
    rethrow_failure_locked();
    if (!slots_)
      throw std::logic_error("target counts require an admitted wave");
  }
  torch_cuda::TorchCudaStreamGuard guard(launch_);
  try {
    // Exactly one scalar collective per logical microbatch, in admission order.
    // A slot's worker resumes immediately; it never waits for another wave.
    for (std::size_t lane = 0; lane < slots_; ++lane) {
      {
        std::unique_lock lock(mutex_);
        condition_.wait(lock, [&] { return failure_ || published_[lane]; });
        rethrow_failure_locked();
        if (resolved_[lane])
          continue;
      }
      auto count = device_counts_.narrow(0, static_cast<std::int64_t>(lane), 1);
      count.fill_(host_counts_[lane]);
      if (work_)
        work_->join(work_->all_reduce(distributed_, count));
      ready_[lane].record(
          torch_cuda::getCurrentCUDAStream(torch_cuda::checked_device_index(device_id_)));
      {
        std::lock_guard lock(mutex_);
        rethrow_failure_locked();
        resolved_[lane] = true;
      }
      condition_.notify_all();
    }
  } catch (...) {
    fail(std::current_exception());
    std::lock_guard lock(mutex_);
    rethrow_failure_locked();
  }
}

DeviceLossNormalizer TrainingTargetCounts::State::consume(const std::size_t lane,
                                                          const cudaStream_t stream) {
  {
    std::unique_lock lock(mutex_);
    rethrow_failure_locked();
    if (lane >= slots_)
      throw std::runtime_error("target count slot out of range");
    condition_.wait(lock, [&] { return failure_ || resolved_[lane]; });
    rethrow_failure_locked();
    if (consumers_[lane])
      throw std::logic_error("target count slot consumed twice");
    consumers_[lane] =
        torch_cuda::getStreamFromExternal(stream, torch_cuda::checked_device_index(device_id_));
  }
  const auto consumer = *consumers_[lane];
  torch_cuda::TorchCudaStreamGuard stream_guard(consumer);
  ready_[lane].block(consumer);
  device_counts_.record_stream(consumer);
  auto value = device_counts_.select(0, static_cast<std::int64_t>(lane)).to(torch::kFloat32);
  consumed_[lane].record(consumer);
  return {std::move(value)};
}

void TrainingTargetCounts::State::end_wave() {
  std::lock_guard lock(mutex_);
  rethrow_failure_locked();
  if (!slots_ || !std::all_of(resolved_.begin(), resolved_.begin() + slots_,
                              [](bool resolved) { return resolved; }))
    throw std::logic_error("target count wave closed before all counts resolved");
  slots_ = 0;
}

void TrainingTargetCounts::State::finish_attempt() {
  std::lock_guard lock(mutex_);
  rethrow_failure_locked();
  if (!active_ || finished_ || slots_ || admitted_ != contributions_)
    throw std::logic_error("incomplete target count attempt");
  {
    torch_cuda::TorchCudaStreamGuard guard(launch_);
    // Include the final conversion reads, including those on distinct lane
    // streams. Empty ranks still fence all scalar collectives on launch_.
    join_consumers(consumers_.size());
    if (work_)
      work_->record_completion();
    else
      local_completed_.record(launch_);
  }
  // The metric handoff runs on the caller stream, which need not be launch_.
  // Its physical completion must prove this fence without relying on gradients.
  if (work_)
    work_->block_current_stream();
  else {
    const auto current =
        torch_cuda::getCurrentCUDAStream(torch_cuda::checked_device_index(device_id_));
    if (current != launch_)
      local_completed_.block(current);
  }
  finished_ = true;
}

void TrainingTargetCounts::State::finalize_attempt() {
  std::lock_guard lock(mutex_);
  rethrow_failure_locked();
  if (!finished_)
    throw std::logic_error("target count finalization before attempt handoff");
  if (work_ ? !work_->release_completed() : !local_completed_.query())
    throw std::logic_error("target count finalization before metric completion");
  active_ = finished_ = false;
}

void TrainingTargetCounts::State::fail(std::exception_ptr failure) noexcept {
  {
    std::lock_guard lock(mutex_);
    if (failure_)
      return;
    failure_ = failure;
  }
  condition_.notify_all();
  distributed_abort(distributed_, failure);
}

void TrainingTargetCounts::State::rethrow_failure_locked() const {
  if (failure_)
    std::rethrow_exception(failure_);
}

TrainingTargetCounts::TrainingTargetCounts(std::size_t capacity, std::size_t contributions,
                                           int device, const DistributedContext& group)
    : state_(std::make_shared<State>(capacity, contributions, device, group)) {
}

TrainingTargetCounts::~TrainingTargetCounts() noexcept {
  retire();
}

void TrainingTargetCounts::retire() noexcept {
  if (!state_)
    return;
  // Waves drain their futures before the final borrower releases this owner.
  // Count conversions may have been queued before a worker failed, so settle
  // both the publisher and the bounded consumer-stream inventory.
  cudaError_t failure = state_->work_ ? state_->work_->retire() : cudaSuccess;
  if (failure == cudaSuccess)
    try {
      torch_cuda::TorchCudaDeviceGuard device(torch_cuda::checked_device_index(state_->device_id_));
      failure = cudaStreamSynchronize(state_->launch_.stream());
      for (const auto& stream : state_->consumers_)
        if (stream) {
          const auto status = cudaStreamSynchronize(stream->stream());
          if (failure == cudaSuccess)
            failure = status;
        }
    } catch (...) {
      if (failure == cudaSuccess)
        failure = cudaErrorUnknown;
    }
  retirement_.ReleaseOrQuarantine(std::move(state_), failure);
}

void TrainingTargetCounts::begin_attempt() {
  state_->begin_attempt();
}

void TrainingTargetCounts::begin_wave(std::size_t slots) {
  state_->begin_wave(slots);
}

void TrainingTargetCounts::publish(std::size_t lane, std::int64_t count) {
  state_->publish(lane, count);
}

void TrainingTargetCounts::resolve() {
  state_->resolve();
}

DeviceLossNormalizer TrainingTargetCounts::consume(std::size_t lane, cudaStream_t stream) {
  return state_->consume(lane, stream);
}

void TrainingTargetCounts::end_wave() {
  state_->end_wave();
}

void TrainingTargetCounts::finish_attempt() {
  state_->finish_attempt();
}

void TrainingTargetCounts::finalize_attempt() {
  state_->finalize_attempt();
}

void TrainingTargetCounts::fail(std::exception_ptr failure) noexcept {
  state_->fail(std::move(failure));
}

GradScaler::GradScaler(const bool enabled, const float init_scale, const float growth_factor,
                       const float backoff_factor, const int growth_interval)
    : enabled_(enabled),
      scale_(init_scale),
      growth_factor_(growth_factor),
      backoff_factor_(backoff_factor),
      growth_interval_(growth_interval) {
}

torch::Tensor GradScaler::scale(const torch::Tensor& loss) {
  return enabled_ ? loss * scale_ : loss;
}

void GradScaler::update(const bool found_inf) {
  if (!enabled_)
    return;
  if (found_inf) {
    scale_ *= backoff_factor_;
    growth_tracker_ = 0;
  } else if (++growth_tracker_ >= growth_interval_) {
    const auto candidate = scale_ * growth_factor_;
    if (std::isfinite(candidate))
      scale_ = candidate;
    growth_tracker_ = 0;
  }
}

bool GradScaler::enabled() const noexcept {
  return enabled_;
}

float GradScaler::current_scale() const noexcept {
  return scale_;
}

int GradScaler::growth_tracker() const noexcept {
  return growth_tracker_;
}

void GradScaler::load_state(const float scale, const int growth_tracker) noexcept {
  if (enabled_) {
    scale_ = scale;
    growth_tracker_ = std::max(0, growth_tracker);
  }
}

void GradScaler::ensure_device_state(const torch::Device& device) {
  if (found_inf_device_.defined() && found_inf_device_.device() == device)
    return;
  const auto options = torch::TensorOptions().dtype(torch::kFloat32).device(device);
  found_inf_device_ = torch::zeros({}, options);
  inverse_scale_device_ = torch::ones({}, options);
}

torch::Tensor GradScaler::check_and_unscale_gradients_(const std::vector<torch::Tensor>& gradients,
                                                       const torch::Device& device) {
  ensure_device_state(device);
  found_inf_device_.zero_();
  inverse_scale_device_.fill_(enabled_ ? 1.0f / scale_ : 1.0f);
  if (!gradients.empty())
    at::_amp_foreach_non_finite_check_and_unscale_(gradients, found_inf_device_,
                                                   inverse_scale_device_);
  return found_inf_device_;
}

torch::Tensor loss_value_or_zero(const CriterionResult& losses, const torch::Device& device,
                                 CriterionTerm term) {
  if (const auto* value = losses.find({term}))
    return *value;
  return torch::zeros({}, torch::TensorOptions().dtype(torch::kFloat32).device(device));
}

TrainingScalarPacket::Tensors ordinary_scalar_tensors(const CriterionResult& losses,
                                                      const torch::Tensor& total,
                                                      const torch::Tensor& auxiliary) {
  TrainingScalarPacket::Tensors values;
  TrainingScalarPacket::set<^^TrainingScalars::total>(values, total);
  TrainingScalarPacket::set<^^TrainingScalars::auxiliary_weighted>(values, auxiliary);
  CriterionSchema::visit_metrics<TrainingScalars>([&]<CriterionTerm Term, std::meta::info Member> {
    TrainingScalarPacket::set<Member>(values, losses.main[Term]);
  });
  return values;
}

RoutedTrainingLoss compute_routed_training_loss(
    NativeRfDetrModel& model, const TrainingSupervisionRoute route, const ModelOutputs& outputs,
    const PreparedTargets& targets, const DeviceLossNormalizer& normalizer,
    const DetectionConfig& detection_config, std::vector<MaskLossObservation>* observation) {
  if (route_uses_match_free(route)) {
    const auto loss = model.supervision_loss(outputs, targets, normalizer, true);
    TrainingScalarPacket::Tensors scalars;
    TrainingScalarPacket::set<^^TrainingScalars::total>(scalars, loss.total);
    CriterionSchema::visit_components<TrainingLossComponents>(
        [&]<std::meta::info Term, std::meta::info Field, CriterionDomain> {
          constexpr auto metric =
              CriterionSchema::named_member<TrainingScalars>(std::meta::identifier_of(Term));
          TrainingScalarPacket::set<metric>(scalars, loss.main.[:Field:]);
        });
    TrainingScalarPacket::set<^^TrainingScalars::correspondence_weighted>(scalars,
                                                                          loss.correspondence);
    TrainingScalarPacket::set<^^TrainingScalars::auxiliary_weighted>(scalars, loss.auxiliary);
    if (route_uses_denoising(route))
      TrainingScalarPacket::set<^^TrainingScalars::denoising_weighted>(scalars, loss.denoising);
    return {loss.total, loss.classification, loss.box + loss.giou, {}, std::move(scalars)};
  }
  const double group_divisor =
      detection_config.sum_group_losses ? 1.0 : static_cast<double>(detection_config.group_detr);
  const auto num_boxes = torch::clamp_min(normalizer.target_count * group_divisor, 1.0);
  DetectionStatisticsPacket::Tensors statistics;
  auto ordinary_terms = detection_loss_terms(outputs, targets, detection_config, true, num_boxes,
                                             {}, &statistics, observation);
  torch::Tensor auxiliary;
  auto total = weighted_detection_loss(ordinary_terms, detection_config,
                                       outputs.main.pred_logits.device(), &auxiliary);
  auto scalars = ordinary_scalar_tensors(ordinary_terms, total, auxiliary);
  auto classification = loss_value_or_zero(ordinary_terms, outputs.main.pred_logits.device(),
                                           CriterionTerm::classification);
  auto box =
      loss_value_or_zero(ordinary_terms, outputs.main.pred_logits.device(), CriterionTerm::l1);
  if (route_uses_denoising(route)) {
    const auto denoising = model.supervision_loss(outputs, targets, normalizer, true);
    total = total + denoising.total;
    TrainingScalarPacket::set<^^TrainingScalars::denoising_weighted>(scalars, denoising.total);
    classification = classification + denoising.classification;
    box = box + denoising.box + denoising.giou;
  }
  TrainingScalarPacket::set<^^TrainingScalars::total>(scalars, total);
  return {std::move(total),          std::move(classification), std::move(box),
          std::move(ordinary_terms), std::move(scalars),        std::move(statistics)};
}
}  // namespace mmltk::backend::models::rfdetr
