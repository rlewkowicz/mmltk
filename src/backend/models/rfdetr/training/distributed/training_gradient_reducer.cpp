#include "detail/training_gradient_reducer.h"
#include "detail/training_publication_timing.h"
#include "training_observation.h"
#include "detail/training_distributed.h"
#include <torch/csrc/distributed/c10d/reducer.hpp>
#include <ATen/cuda/CUDAEvent.h>
#include <ATen/ops/_foreach_add.h>
#include "backend/ml/cuda/numa_host_tensor.h"
#include "pch_std.h"

namespace mmltk::backend::models::rfdetr {
/// Uses Torch stream guards and device-local host allocation helpers for gradient reduction.
namespace tc = mmltk::backend::ml::cuda;

/// Coordinates hook arrivals, ordered bucket sums and final usage projection for one model.
struct TrainingGradientReducer::Impl final {
  /// Binds a canonical optimizer parameter to its reduction and handoff storage.
  struct Parameter {
    /// Ordered optimizer name associated with the master leaf.
    std::string name;
    /// Active dense floating CUDA leaf receiving the final gradient.
    torch::Tensor master;
    /// Strided alias of this parameter's portion of the flat bucket.
    torch::Tensor view;
    /// Reduced or safely retained direct value awaiting global usage confirmation.
    torch::Tensor gradient;
    /// Index of the backward-order bucket holding this parameter.
    std::size_t bucket = 0;
  };

  /// Groups compatible gradient views under a single accumulation fence and collective.
  struct Bucket {
    /// Contiguous accumulation storage shared by all member gradients.
    torch::Tensor values;
    /// Submission index used to join this bucket's distributed sum.
    std::size_t work_slot = 0;
    /// Canonical parameter indices in bucket order.
    std::vector<std::size_t> parameters;
    /// Number of logical contributions closed for this bucket.
    std::size_t closed = 0;
    /// Accumulation event recorded once the last contribution closes.
    at::cuda::CUDAEvent ready;
  };

  /// Tracks gradient hooks and bucket completion for one physical lane.
  struct Slot {
    /// Active lane tensors matching the master's shapes, strides, types and devices.
    std::vector<torch::Tensor> leaves;
    /// Registered hook identifiers paired with lane leaves for later removal.
    std::vector<unsigned> hooks;
    /// Produced tensor handles retained until their bucket addition is enqueued.
    std::vector<torch::Tensor> gradients;
    /// Per-leaf events ordering accumulation after producer stream writes.
    std::vector<at::cuda::CUDAEvent> produced;
    /// Number of expected hook arrivals still missing from each bucket.
    std::vector<std::size_t> remaining;
    /// Per-bucket guard preventing a contribution from being applied twice.
    std::vector<bool> closed;
    /// Permits hook arrivals for one outstanding backward pass.
    bool armed = false;

    /// Resets per-bucket closure and arrival counts for a new contribution.
    void arm(const std::vector<Bucket>& buckets) {
      std::fill(closed.begin(), closed.end(), false);
      for (std::size_t b = 0; b < buckets.size(); ++b)
        remaining[b] = buckets[b].parameters.size();
      armed = true;
    }
  };

  /// Retains the rank context and launch stream, obtains an accumulation stream and rejects zero
  /// bucket capacity.
  Impl(const DistributedContext& group, int device_id, tc::TorchCudaStream stream,
       std::size_t bytes)
      : distributed(group),
        device(device_id),
        launch(stream),
        accumulation(tc::getStreamFromPool(false, tc::checked_device_index(device_id))),
        bucket_bytes(bytes) {
    if (!bytes)
      throw std::invalid_argument("gradient bucket capacity must be positive");
  }

  /// Unregisters installed hooks before releasing lane storage.
  ~Impl() { remove_hooks(); }

  /// Removes each registered gradient callback from its corresponding lane leaf.
  void remove_hooks() noexcept {
    for (auto& slot : slots)
      for (std::size_t i = 0; i < slot.hooks.size(); ++i)
        slot.leaves[i].remove_hook(slot.hooks[i]);
  }

  /// Rethrows the first retained failure before another state transition.
  void check() const {
    if (failure)
      std::rethrow_exception(failure);
  }

  /// Rebuilds matching hooks and bounded backward-order regions at a drained boundary, rejecting
  /// incompatible or inactive leaves.
  void rebuild(const std::vector<std::string>& names, const std::vector<torch::Tensor>& master,
               const std::vector<std::vector<torch::Tensor>>& leaves) {
    std::lock_guard lock(mutex);
    check();
    if (active)
      throw std::logic_error("gradient membership can only change at a drained boundary");
    if (names.size() != master.size() || master.empty() || leaves.empty())
      throw std::invalid_argument("invalid gradient binding inventory");
    launch.synchronize();
    accumulation.synchronize();
    for (auto& parameter : parameters)
      parameter.master.mutable_grad() = torch::Tensor{};
    remove_hooks();
    slots.clear();
    buckets.clear();
    parameters.clear();
    parameters.resize(master.size());
    tc::TorchCudaStreamGuard guard(accumulation);
    for (const auto& tensor : master)
      if (!tensor.requires_grad() || !tensor.is_leaf() || !tensor.is_cuda() ||
          tensor.device().index() != device || !tensor.is_floating_point() ||
          !tensor.is_non_overlapping_and_dense())
        throw std::invalid_argument("gradient reducer requires active dense CUDA leaves");
    direct_layout = std::ranges::all_of(
        master, [](const auto& parameter) { return parameter.is_contiguous(); });
    // c10d groups across intervening dtypes and checks limits after insertion.
    // Bound its input to contiguous backward-order regions so ready early
    // tensors cannot wait for a later region, nor overflow a multi-tensor bucket.
    std::vector<torch::Tensor> region;
    for (std::size_t end = master.size(); end != 0;) {
      const auto region_end = end;
      std::size_t bytes = 0;
      region.clear();
      do {
        const auto& tensor = master[end - 1];
        const auto tensor_bytes = tensor.nbytes();
        if (!region.empty() && (tensor.scalar_type() != region.front().scalar_type() ||
                                tensor.device() != region.front().device() ||
                                bytes > bucket_bytes || tensor_bytes > bucket_bytes - bytes))
          break;
        region.push_back(tensor);
        bytes += tensor_bytes;
        --end;
      } while (end != 0);
      const auto [assignment, limits] =
          c10d::compute_bucket_assignment_by_size(region, {bucket_bytes});
      for (const auto& indices : assignment) {
        buckets.emplace_back();
        auto& bucket = buckets.back();
        std::int64_t elements = 0;
        for (auto reverse : indices) {
          const auto i = region_end - 1 - reverse;
          parameters[i] = {names[i], master[i], {}, {}, buckets.size() - 1};
          bucket.parameters.push_back(i);
          elements += master[i].numel();
        }
        bucket.values = torch::zeros(
            {elements}, master[bucket.parameters.front()].options().requires_grad(false));
        std::int64_t offset = 0;
        for (auto i : bucket.parameters) {
          auto& p = parameters[i];
          p.view = bucket.values.as_strided(p.master.sizes(), p.master.strides(), offset);
          offset += p.master.numel();
        }
      }
    }
    const auto usage_size = static_cast<std::int64_t>(parameters.size());
    if (distributed.enabled) {
      work = std::make_unique<TrainingCollectiveWork>(device, buckets.size() + 1);
      usage =
          torch::empty({usage_size},
                       torch::TensorOptions().dtype(torch::kInt32).device(tc::cuda_device(device)));
      host_usage = tc::numa_empty({usage_size}, torch::kInt32, device);
    } else {
      host_usage = torch::empty({usage_size}, torch::TensorOptions().dtype(torch::kInt32));
    }
    finite_gradients.clear();
    finite_gradients.reserve(parameters.size());
    sources.reserve(parameters.size());
    destinations.reserve(parameters.size());
    slots.resize(leaves.size());
    for (std::size_t s = 0; s < slots.size(); ++s) {
      auto& slot = slots[s];
      slot.leaves = leaves[s];
      if (slot.leaves.size() != parameters.size())
        throw std::invalid_argument("lane gradient inventory differs");
      slot.gradients.resize(parameters.size());
      slot.produced.resize(parameters.size());
      slot.remaining.resize(buckets.size());
      slot.closed.resize(buckets.size());
      slot.hooks.reserve(parameters.size());
      for (std::size_t i = 0; i < parameters.size(); ++i) {
        const auto& tensor = slot.leaves[i];
        const auto& master_tensor = parameters[i].master;
        if (!tensor.requires_grad() || !tensor.is_leaf() ||
            tensor.sizes() != master_tensor.sizes() ||
            tensor.strides() != master_tensor.strides() ||
            tensor.options().dtype() != master_tensor.options().dtype() ||
            tensor.device() != master_tensor.device())
          throw std::invalid_argument("lane leaf does not match canonical gradient binding");
        slot.hooks.push_back(tensor.register_hook([this, s, i](const torch::Tensor& gradient) {
          hook(s, i, gradient);
          return gradient;
        }));
      }
    }
    accumulation.synchronize();
  }

  /// Launches successive fully contributed buckets only after the count communication turn opens.
  void launch_ready() {
    if (!counts_submitted || direct)
      return;
    tc::TorchCudaStreamGuard guard(launch);
    while (next_bucket < buckets.size() && buckets[next_bucket].closed == expected) {
      auto& bucket = buckets[next_bucket];
      bucket.ready.block(launch);
      bucket.values.record_stream(launch);
      if (work)
        bucket.work_slot = work->all_reduce(distributed, bucket.values,
                                            observation ? &timings[next_bucket] : nullptr);
      ++next_bucket;
    }
  }

  /// Records optional accumulation timing without making observation failures fatal.
  void mark_ready() noexcept {
    if (observation) {
      try {
        gradients_ready->record(accumulation);
        ready_recorded = true;
      } catch (...) {
        ready_recorded = false;
      }
    }
  }

  /// Records bucket readiness when its final logical contribution closes.
  void close_contribution(Bucket& bucket) {
    if (++bucket.closed == expected) {
      mark_ready();
      bucket.ready.record(accumulation);
    }
  }

  /// Waits on produced leaves, adds available gradients as a group and releases their handles once
  /// queued.
  void close(Slot& slot, std::size_t ordinal) {
    if (slot.closed[ordinal])
      return;
    torch::NoGradGuard no_grad;
    tc::TorchCudaStreamGuard guard(accumulation);
    auto& bucket = buckets[ordinal];
    sources.clear();
    destinations.clear();
    for (auto i : bucket.parameters) {
      auto& value = slot.gradients[i];
      if (!value.defined())
        continue;
      slot.produced[i].block(accumulation);
      value.record_stream(accumulation);
      sources.push_back(value);
      destinations.push_back(parameters[i].view);
      host_usage.data_ptr<std::int32_t>()[i] = 1;
    }
    if (!sources.empty())
      at::_foreach_add_(destinations, sources);
    for (auto i : bucket.parameters)
      slot.gradients[i] = torch::Tensor{};
    sources.clear();
    destinations.clear();
    slot.closed[ordinal] = true;
    close_contribution(bucket);
    launch_ready();
  }

  /// Retains a gradient only during an armed contribution, closing ready buckets or deferring a
  /// single direct producer to collection.
  void hook(std::size_t s, std::size_t i, const torch::Tensor& gradient) {
    std::lock_guard lock(mutex);
    check();
    auto& slot = slots.at(s);
    if (!active || !slot.armed || slot.gradients[i].defined() || slot.closed[parameters[i].bucket])
      throw std::logic_error("gradient hook outside its contribution");
    slot.gradients[i] = gradient;
    // For one producer, autograd joins its internal backward streams onto the
    // caller before returning. collect() fences that complete inventory once.
    if (direct)
      return;
    slot.produced[i].record(tc::getCurrentCUDAStream(tc::checked_device_index(device)));
    auto& remaining = slot.remaining[parameters[i].bucket];
    if (--remaining == 0)
      close(slot, parameters[i].bucket);
  }

  /// Shared communication context retained alongside work through any terminal retirement.
  DistributedContext distributed;
  /// CUDA ordinal required by master parameters and lane leaves.
  int device;
  /// Session stream serializing ordered gradient and usage collectives.
  tc::TorchCudaStream launch;
  /// Stream adding lane gradients and recording bucket readiness.
  tc::TorchCudaStream accumulation;
  /// Caller stream required to remain stable through direct single-producer collection.
  std::optional<tc::TorchCudaStream> direct_producer;
  /// Target byte bound for compatible multi-parameter reduction regions.
  std::size_t bucket_bytes;
  /// Serializes worker callbacks and main-thread attempt transitions.
  mutable std::mutex mutex;
  /// First exception retained for later reducer operations.
  std::exception_ptr failure;
  /// Canonical optimizer-order bindings to bucket views.
  std::vector<Parameter> parameters;
  /// Ordered publication groups arranged in backward traversal order.
  std::vector<Bucket> buckets;
  /// Per-lane leaf bindings and in-flight contribution records.
  std::vector<Slot> slots;
  /// Event protecting bucket reuse against preceding optimizer access.
  at::cuda::CUDAEvent optimizer_done;
  /// Event ordering optimizer-stream access after launch-stream handoff.
  at::cuda::CUDAEvent completed;
  /// Optional event marking gradient production for measured overlap.
  std::optional<at::cuda::CUDAEvent> gradients_ready;
  /// Per-bucket diagnostic intervals independent of communication custody.
  std::vector<detail::TrainingPublicationTiming> timings;
  /// Optional run sink borrowed through the measured attempt.
  TrainingRunObservation* observation{};
  /// Indicates whether the diagnostic readiness event was recorded successfully.
  bool ready_recorded{};
  /// Temporary produced tensors participating in one grouped addition.
  std::vector<torch::Tensor> sources;
  /// Corresponding writable bucket views for grouped addition.
  std::vector<torch::Tensor> destinations;
  /// Borrowed inventory returned for finite checks and unscaling before gradient installation.
  std::vector<torch::Tensor> finite_gradients;
  /// Device integer flags summed to discover globally used parameters.
  torch::Tensor usage;
  /// Host usage flags updated locally and populated by distributed readback.
  torch::Tensor host_usage;
  /// Keeps bucket and usage submissions alive through the later metric fence.
  std::unique_ptr<TrainingCollectiveWork> work;
  /// Required number of logical contributions including empty ranks.
  std::size_t expected = 0;
  /// Number of armed or explicitly empty contributions admitted this attempt.
  std::size_t admitted = 0;
  /// Number of collected or empty contributions fully accounted for.
  std::size_t finished = 0;
  /// First ordered bucket still awaiting launch.
  std::size_t next_bucket = 0;
  /// Marks an attempt that has begun and awaits final usage projection.
  bool active = false;
  /// Opens gradient publication after target-count submissions are complete.
  bool counts_submitted = false;
  /// Records whether every master tensor is contiguous for direct handoff.
  bool direct_layout = false;
  /// Enables the one-lane, one-contribution local path when layout permits.
  bool direct = false;
  /// Guards the interval between optimizer-stream handoff and finalized usage.
  bool handed_off = false;
};

TrainingGradientReducer::TrainingGradientReducer(
    const DistributedContext& group, int device, tc::TorchCudaStream stream,
    const std::vector<std::string>& names, const std::vector<torch::Tensor>& master,
    const std::vector<std::vector<torch::Tensor>>& leaves, std::size_t bytes)
    : impl_(std::make_shared<Impl>(group, device, stream, bytes)) {
  try {
    impl_->rebuild(names, master, leaves);
  } catch (...) {
    retire();
    throw;
  }
}

TrainingGradientReducer::~TrainingGradientReducer() {
  retire();
}

void TrainingGradientReducer::retire() noexcept {
  if (!impl_)
    return;
  if (impl_->active)
    abort(std::make_exception_ptr(std::runtime_error("training gradient attempt abandoned")));
  // A failed or absent stream join cannot be repaired by synchronizing only
  // application streams. Retain the complete trajectory with its collective slots.
  if (impl_->work && impl_->work->retire() != cudaSuccess) {
    retirement_.ReleaseOrQuarantine(std::move(impl_), cudaErrorUnknown);
    return;
  }
  // The session drains worker futures before retirement. Retain all hook,
  // Work, tensor, event and stream custody on a terminal CUDA failure.
  cudaError_t status = cudaSuccess;
  try {
    tc::TorchCudaDeviceGuard device(tc::checked_device_index(impl_->device));
    // Settled slots never call Work::wait again after transport shutdown.
    const auto settle = [&](tc::TorchCudaStream stream) {
      const auto result = cudaStreamSynchronize(stream.stream());
      if (status == cudaSuccess)
        status = result;
    };
    settle(impl_->accumulation);
    settle(impl_->launch);
    if (impl_->direct_producer)
      settle(*impl_->direct_producer);
  } catch (...) {
    status = cudaErrorUnknown;
  }
  retirement_.ReleaseOrQuarantine(std::move(impl_), status);
}

void TrainingGradientReducer::rebuild(const std::vector<std::string>& names,
                                      const std::vector<torch::Tensor>& master,
                                      const std::vector<std::vector<torch::Tensor>>& leaves) {
  impl_->rebuild(names, master, leaves);
}

void TrainingGradientReducer::begin_attempt(std::size_t count,
                                            TrainingRunObservation* observation) {
  auto& p = *impl_;
  std::lock_guard lock(p.mutex);
  p.check();
  if (p.active || !count)
    throw std::logic_error("invalid gradient attempt admission");
  torch::NoGradGuard no_grad;
  p.observation = p.work ? observation : nullptr;
  if (p.observation) {
    p.ready_recorded = false;
    try {
      if (!p.gradients_ready)
        p.gradients_ready.emplace(cudaEventDefault);
      p.timings.resize(p.buckets.size());
    } catch (...) {
      ++p.observation->missing_publications;
      p.observation = nullptr;
    }
  }
  p.direct = !p.distributed.enabled && count == 1 && p.slots.size() == 1 && p.direct_layout;
  // The optimizer's preceding reads/writes must finish before bucket reuse.
  p.optimizer_done.record(tc::getCurrentCUDAStream(tc::checked_device_index(p.device)));
  p.optimizer_done.block(p.accumulation);
  tc::TorchCudaStreamGuard guard(p.accumulation);
  p.finite_gradients.clear();
  for (auto& parameter : p.parameters) {
    parameter.master.mutable_grad() = torch::Tensor{};
    parameter.gradient = torch::Tensor{};
  }
  for (auto& bucket : p.buckets) {
    if (!p.direct)
      bucket.values.zero_();
    bucket.closed = 0;
  }
  p.host_usage.zero_();
  p.expected = count;
  p.admitted = p.finished = p.next_bucket = 0;
  p.counts_submitted = false;
  p.handed_off = false;
  p.active = true;
}

void TrainingGradientReducer::arm(std::size_t index) {
  // CLEANUP-IGNORE: The reducer lock, failure check, and slot lookup precede different arm and collection transitions; extracting a callback lock wrapper would obscure ownership.
  auto& p = *impl_;
  std::lock_guard lock(p.mutex);
  p.check();
  auto& slot = p.slots.at(index);
  if (!p.active || slot.armed || p.admitted == p.expected)
    throw std::logic_error("invalid gradient contribution admission");
  if (p.direct) {
    p.direct_producer = tc::getCurrentCUDAStream(tc::checked_device_index(p.device));
    p.optimizer_done.block(*p.direct_producer);
  }
  slot.arm(p.buckets);
  ++p.admitted;
}

void TrainingGradientReducer::collect(std::size_t index) {
  // CLEANUP-IGNORE: The reducer lock, failure check, and slot lookup precede different arm and collection transitions; extracting a callback lock wrapper would obscure ownership.
  auto& p = *impl_;
  std::lock_guard lock(p.mutex);
  p.check();
  auto& slot = p.slots.at(index);
  if (!slot.armed)
    throw std::logic_error("gradient graph returned without an armed contribution");
  if (p.direct) {
    torch::NoGradGuard no_grad;
    const auto producer = tc::getCurrentCUDAStream(tc::checked_device_index(p.device));
    if (producer != *p.direct_producer)
      throw std::logic_error("direct gradient contribution changed its caller stream");
    for (std::size_t i = 0; i < p.parameters.size(); ++i) {
      auto& gradient = slot.gradients[i];
      if (!gradient.defined())
        continue;
      auto& parameter = p.parameters[i];
      // Autograd may return aliased or expanded derivatives. Only exclusively
      // owned dense storage can be unscaled/clipped in place without changing
      // another gradient or a saved/input tensor. Others use the existing view.
      if (gradient.use_count() == 1 && gradient.storage().use_count() == 1 &&
          gradient.storage().resizable() && gradient.is_non_overlapping_and_dense() &&
          gradient.strides() == parameter.master.strides()) {
        parameter.gradient = std::move(gradient);
      } else {
        gradient.record_stream(producer);
        parameter.view.record_stream(producer);
        parameter.view.copy_(gradient);
        parameter.gradient = parameter.view;
        gradient = torch::Tensor{};
      }
      p.host_usage.data_ptr<std::int32_t>()[i] = 1;
    }
    p.completed.record(producer);
    p.completed.block(p.launch);
  } else {
    for (std::size_t b = 0; b < p.buckets.size(); ++b)
      p.close(slot, b);
  }
  slot.armed = false;
  ++p.finished;
}

void TrainingGradientReducer::contribute_empty() {
  // CLEANUP-IGNORE: Locking and checking this reducer precede distinct contribution, handoff, and finalization transitions; the reducer already owns their shared state.
  auto& p = *impl_;
  std::lock_guard lock(p.mutex);
  p.check();
  if (!p.active || p.admitted == p.expected)
    throw std::logic_error("invalid empty gradient contribution");
  ++p.admitted;
  ++p.finished;
  tc::TorchCudaStreamGuard guard(p.accumulation);
  for (auto& bucket : p.buckets)
    p.close_contribution(bucket);
  p.launch_ready();
}

void TrainingGradientReducer::enable_gradient_launch_after_counts() {
  auto& p = *impl_;
  std::lock_guard lock(p.mutex);
  p.check();
  if (!p.active)
    throw std::logic_error("gradient launch outside attempt");
  p.counts_submitted = true;
  p.launch_ready();
}

const std::vector<torch::Tensor>& TrainingGradientReducer::finish_attempt() {
  // CLEANUP-IGNORE: Locking and checking this reducer precede distinct contribution, handoff, and finalization transitions; the reducer already owns their shared state.
  auto& p = *impl_;
  std::lock_guard lock(p.mutex);
  p.check();
  if (!p.active || p.handed_off || !p.counts_submitted || p.admitted != p.expected ||
      p.finished != p.expected || (!p.direct && p.next_bucket != p.buckets.size()))
    throw std::logic_error("incomplete gradient attempt");
  const auto optimizer_stream = tc::getCurrentCUDAStream(tc::checked_device_index(p.device));
  {
    tc::TorchCudaStreamGuard guard(p.launch);
    if (p.work) {
      for (auto& bucket : p.buckets)
        p.work->join(bucket.work_slot);
      p.usage.copy_(p.host_usage, true);
      p.work->join(p.work->all_reduce(p.distributed, p.usage));
      p.host_usage.copy_(p.usage, true);
      // Retain Work and both usage buffers through the later metric host fence.
      p.work->record_completion();
    }
    for (std::size_t i = 0; i < p.parameters.size(); ++i) {
      auto& parameter = p.parameters[i];
      if (!p.direct && (p.work || p.host_usage.const_data_ptr<std::int32_t>()[i]))
        parameter.gradient = parameter.view;
      if (parameter.gradient.defined()) {
        parameter.gradient.record_stream(optimizer_stream);
        p.finite_gradients.push_back(parameter.gradient);
      }
    }
    p.completed.record(p.launch);
    p.completed.block(optimizer_stream);
  }
  p.handed_off = true;
  return p.finite_gradients;
}

void TrainingGradientReducer::finalize_attempt() {
  // CLEANUP-IGNORE: Locking and checking this reducer precede distinct contribution, handoff, and finalization transitions; the reducer already owns their shared state.
  auto& p = *impl_;
  std::lock_guard lock(p.mutex);
  p.check();
  if (!p.active || !p.handed_off)
    throw std::logic_error("gradient usage projection before device handoff");
  if (p.work && !p.work->release_completed())
    throw std::logic_error("gradient usage projection before metric completion");
  if (p.observation) {
    // Ordinary stream and metric fences have already released the transport.
    // This CPU wait retires only our disjoint observation events. No production
    // stream consumes an observation or relies on it for transport custody.
    const auto started = std::chrono::steady_clock::now();
    for (auto& timing : p.timings) {
      if (!timing.recorded || !p.ready_recorded) {
        ++p.observation->missing_publications;
        continue;
      }
      try {
        timing.end.synchronize();
        const auto published = timing.begin.elapsed_time(timing.end);
        p.observation->publication_ms += published;
        p.observation->overlap_ms +=
            std::clamp(timing.begin.elapsed_time(*p.gradients_ready), 0.F, published);
        ++p.observation->publication_samples;
      } catch (...) {
        ++p.observation->missing_publications;
      }
      timing.recorded = false;
    }
    p.observation->observation_wait_seconds +=
        std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
  }
  const auto* used = p.host_usage.const_data_ptr<std::int32_t>();
  for (std::size_t i = 0; i < p.parameters.size(); ++i)
    if (used[i])
      p.parameters[i].master.mutable_grad() = p.parameters[i].gradient;
  p.active = false;
}

void TrainingGradientReducer::abort(std::exception_ptr error) noexcept {
  auto& p = *impl_;
  {
    std::lock_guard lock(p.mutex);
    if (p.failure)
      return;
    p.failure = error;
  }
  distributed_abort(p.distributed, error);
}

std::size_t TrainingGradientReducer::launched_buckets() const {
  std::lock_guard lock(impl_->mutex);
  return impl_->next_bucket;
}

std::size_t TrainingGradientReducer::bucket_count() const {
  std::lock_guard lock(impl_->mutex);
  return impl_->buckets.size();
}
}  // namespace mmltk::backend::models::rfdetr
