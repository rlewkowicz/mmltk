#include "backend/data/loading/compiled_transfer.h"
#include <stop_token>
#include "detail/training_step.h"
#include "training_observation.h"
#include "backend/ml/cuda/torch_cuda_utils.h"
#include "detail/training_lanes.h"
#include "input/detail/training_data_plan.h"
#include "backend/models/rfdetr/contract/workflow_requests.h"
#include "input/detail/target_builder_private.h"
#include "input/detail/gpu_augment_private.h"
#include "backend/models/rfdetr/core/dataset_batch_lease.h"
#include "backend/models/rfdetr/core/layers/batch_norm_layer.h"
#include <deque>
#include <limits>
#include "backend/models/rfdetr/core/detection_ops.h"
#include "backend/models/rfdetr/core/model_tensors.h"
#include "backend/models/rfdetr/core/detection/detail/detection_sampling.h"
#include "backend/models/rfdetr/core/matching/matcher_workspace.h"
#include "frameworks/gpu/cuda/cuda_priority.h"
#include "frameworks/gpu/image/device_context.h"
#include <torch/csrc/autograd/autograd.h>
#include <torch/ordered_dict.h>
#include <torch/utils.h>
#include <ATen/ops/_foreach_copy.h>
#include <algorithm>
#include "common/math/checked_arithmetic.h"
#include <stdexcept>
#include <sstream>
#include <mutex>
#include <optional>
#include <semaphore>
#include <span>
#include <type_traits>
#include <cmath>
#include <filesystem>
#include <torch/serialize.h>
import mmltk.common.logging.profile_utils;

namespace mmltk::backend::models::rfdetr {
/// Checks numeric conversions at the lane and device boundary.
using mmltk::common::math::checked_cast;

/// Reserves host input scratch across worker handoff while target events separately govern GPU
/// reuse. A new annotation job can reuse the buffers once the host finishes queuing their
/// consumers.
class TrainLaneInput final {
public:
  /// Creates target scratch with the requested upload depth.
  explicit TrainLaneInput(std::size_t depth) : targets(depth) {}

  /// Waits for exclusive use of this lane's host input scratch.
  void lock() { available_.acquire(); }

  /// Returns host scratch once its consumers have been queued.
  void unlock() noexcept { available_.release(); }

  /// Owns the lane's reusable image planner and GPU launch buffers.
  std::unique_ptr<GpuBatchAugmenter> augmenter;
  /// Reusable target storage whose physical reuse follows recorded transfer events.
  TargetScratch targets;
  /// Original donor descriptors retained while preparing this lane's input.
  std::vector<TrainingDonorDescriptor> donors;
  /// Optional annotation projection ready to combine with the matching pixel checkout.
  std::optional<PreparedTargets> prepared;

private:
  /// Single permit transferable from submission to the worker releasing the reservation.
  std::binary_semaphore available_{1};
};

/// Ordered model parameter and buffer inventory used to bind replica values.
using TrainingTensors = ModelTensors<torch::OrderedDict<std::string, torch::Tensor>>;

/// Binds source and replica tensor handles for repeated parameter version updates.
class TrainLaneWeights final {
public:
  /// Copies matching named values and optionally retains ordered bindings, throwing on missing
  /// replica tensors.
  static void bind(const TrainingTensors& source, TrainingTensors& destination,
                   TrainLaneWeights* binding) {
    if (binding) {
      binding->sources_.clear();
      binding->destinations_.clear();
      binding->sources_.reserve(source.size());
      binding->destinations_.reserve(source.size());
    }
    torch::NoGradGuard no_grad;
    source.visit([&](ModelTensorKind kind, const std::string& name, const torch::Tensor& tensor) {
      auto* target = destination.entries(kind).find(name);
      if (!target)
        throw std::runtime_error((kind == ModelTensorKind::Parameter
                                      ? "parallel RF-DETR lane is missing parameter: "
                                      : "parallel RF-DETR lane is missing buffer: ") +
                                 name);
      if (binding) {
        binding->sources_.push_back(tensor);
        binding->destinations_.push_back(*target);
      }
      copy(tensor, *target, kind == ModelTensorKind::Parameter);
    });
  }

  /// Checks tensor identities at a drained boundary, rebinding replaced models even when their
  /// object addresses match.
  void refresh(const TrainingTensors& source, TrainingTensors& destination) {
    // At a drained boundary a moved-in model may occupy the same address.
    if (!matches(source, sources_) || !matches(destination, destinations_))
      return bind(source, destination, this);
    torch::NoGradGuard no_grad;
    for (std::size_t index = 0; index < sources_.size(); ++index)
      copy(sources_[index], destinations_[index], index < source.parameters.size());
  }

  /// Copies the latest source values into bound destinations in one grouped operation.
  void copy_version() {
    if (!sources_.empty())
      at::_foreach_copy_(destinations_, sources_);
  }

private:
  /// Copies the value and mirrors gradient eligibility for parameters.
  static void copy(const torch::Tensor& source, torch::Tensor& destination, bool parameter) {
    destination.copy_(source);
    if (parameter)
      destination.requires_grad_(source.requires_grad());
  }

  /// Checks tensor handle identity and order against a retained inventory.
  static bool matches(const TrainingTensors& inventory, const std::vector<torch::Tensor>& bound) {
    if (inventory.size() != bound.size())
      return false;
    std::size_t index = 0;
    bool current = true;
    inventory.visit([&](ModelTensorKind, const auto&, const torch::Tensor& value) {
      if (!bound[index++].is_same(value))
        current = false;
    });
    return current;
  }

  /// Ordered source handles kept for version refreshes.
  std::vector<torch::Tensor> sources_;
  /// Corresponding replica handles receiving grouped copies.
  std::vector<torch::Tensor> destinations_;
};

/// Holds one physical lane's stream, model, completion event and reusable inputs.
struct TrainLaneContext {
  /// Binds the worker stream and allocates the requested depth of target staging.
  TrainLaneContext(torch_cuda::TorchCudaStream lane_stream, const std::size_t staging_depth)
      : stream(std::move(lane_stream)), input(staging_depth) {}

  /// Builds gradient leaves in caller-specified order and rejects absent parameter names.
  void select_gradients(const torch::OrderedDict<std::string, torch::Tensor>& parameters,
                        std::span<const std::string> names) {
    grad_params.clear();
    grad_params.reserve(names.size());
    for (const auto& name : names) {
      const auto* tensor = parameters.find(name);
      if (!tensor)
        throw std::runtime_error("parallel RF-DETR lane is missing trainable parameter: " + name);
      grad_params.push_back(*tensor);
    }
  }

  /// CUDA stream ordering this worker's model and gradient operations.
  torch_cuda::TorchCudaStream stream;
  /// Reusable event borrowed by the main stream to join this lane's results.
  at::cuda::CUDAEvent ready;
  /// Exclusive host preparation buffers and GPU target staging for this lane.
  TrainLaneInput input;
  /// Shared training model or lane-specific replica used by the worker.
  std::shared_ptr<NativeRfDetrModel> model;
  /// Ordered parameter handles on which reducer hooks observe gradients.
  std::vector<torch::Tensor> grad_params;
  /// Retained binding between ordinary model values and this replica.
  TrainLaneWeights weights;
  /// Last source version copied, initially invalid to force synchronization.
  size_t synced_parameter_version = std::numeric_limits<size_t>::max();
};

namespace {
/// Archives defined packet tensors by stable trace ordinal, including per-image target aliases
/// immediately after sampling keys.
template <class Packet>
void archive_trace_packet(torch::serialize::OutputArchive& archive, const char* name,
                          const Packet& packet) {
  torch::serialize::OutputArchive tensors;
  std::size_t index = 0;
  const auto write = [&](const torch::Tensor& value) {
    const auto key = "tensor_" + std::to_string(index++);
    if (value.defined())
      tensors.write(key, value.detach().cpu());
  };
  visit_tensor_packet(packet, [&](const torch::Tensor& value) {
    write(value);
    // Keep the original trace ordinals, including the per-image aliases
    // immediately following the sampling keys. Only tracing requests them.
    if constexpr (std::is_same_v<Packet, PreparedTargets>) {
      if (&value == &packet.sampling_keys)
        for (std::size_t image = 0; image < packet.batch_size; ++image)
          visit_tensor_packet(packet.image(image), write);
    }
  });
  archive.write(name, tensors);
}

/// Writes opted-in CPU copies of inputs, targets, outputs, mask observations and named loss terms.
void write_lane_trace(const std::filesystem::path& path, const torch::Tensor& normalized,
                      const PreparedTargets& targets, const ModelOutputs& outputs,
                      const CriterionResult& terms, const std::vector<MaskLossObservation>& masks) {
  torch::serialize::OutputArchive archive;
  archive.write("normalized", normalized.detach().cpu());
  archive.write("microbatch_key", c10::IValue(std::to_string(targets.microbatch_key)));
  archive_trace_packet(archive, "targets", targets);
  archive_trace_packet(archive, "outputs", outputs);
  archive_trace_packet(archive, "masks", masks);
  torch::serialize::OutputArchive losses;
  terms.for_each([&](CriterionKey key, const torch::Tensor& value) {
    losses.write(criterion_external_name(key), value.detach().cpu());
  });
  archive.write("losses", losses);
  std::filesystem::create_directories(path.parent_path());
  archive.save_to(path.string());
}

/// Uses this lane's seeded image plan to stage matching training targets and rejects an absent
/// augmenter.
void prepare_training_input(TrainLaneContext& lane,
                            const mmltk::backend::data::DatasetLoader& loader,
                            const mmltk::backend::data::Batch& batch, std::uint64_t seed, int epoch,
                            int rank, std::uint64_t sequence, bool include_masks) {
  if (!lane.input.augmenter)
    throw std::runtime_error("parallel RF-DETR train lane is missing its GPU augmenter");
  {
    mmltk::common::logging::ScopedProfile profile_augment{"rfdetr.train.parallel.augment"};
    mmltk::common::logging::ScopedProfile profile_augmentation{
      "benchmark.rfdetr.train.augmentation"};
    lane.input.augmenter->prepare(batch, seed, epoch, rank, sequence, &loader, lane.input.donors);
  }
  {
    mmltk::common::logging::ScopedProfile profile_targets{"rfdetr.train.parallel.targets"};
    const auto& config = lane.model->config();
    lane.input.prepared =
        build_targets(batch, loader.image_height(), loader.image_width(), include_masks,
                      include_masks, lane.stream.device_index(), lane.input.targets, "train",
                      config.num_queries, config.training_supervision,
                      static_cast<int>(lane.model->class_layout()->catalog()->size()),
                      &lane.input.augmenter->batch_plan());
  }
}
}  // namespace

std::optional<mmltk::backend::ml::cuda::CudaEventPool::Lease> record_current_stream_event(
    mmltk::backend::ml::cuda::CudaEventPool& event_pool, const int device_id, const char* context) {
  return event_pool.record(
      reinterpret_cast<std::uintptr_t>(
          torch_cuda::current_torch_cuda_stream_object(torch_cuda::checked_device_index(device_id))
              .stream()),
      context);
}

/// Enqueues a current-stream wait on the borrowed lane completion event and rejects an absent
/// fence.
void wait_for_lane_result(TrainLaneResult& lane_result, int device_id) {
  if (!lane_result.ready_event) {
    throw std::runtime_error("parallel RF-DETR train result is missing a completion event");
  }
  lane_result.ready_event->block(
      torch_cuda::current_torch_cuda_stream_object(torch_cuda::checked_device_index(device_id)));
  lane_result.ready_event = nullptr;
}

/// Records defined CUDA result tensors on the consuming stream to protect allocator reuse.
void record_lane_result_on_current_stream(const TrainLaneResult& lane_result, int device_id) {
  const auto stream =
      torch_cuda::current_torch_cuda_stream_object(torch_cuda::checked_device_index(device_id));
  const auto record_tensor = [&stream](const torch::Tensor& value) {
    if (value.defined() && value.device().is_cuda()) {
      value.record_stream(stream);
    }
  };
  record_tensor(lane_result.loss);
  record_tensor(lane_result.class_loss);
  record_tensor(lane_result.box_loss);
  for (const auto& scalar : lane_result.scalars)
    record_tensor(scalar);
  for (const auto& value : lane_result.statistics)
    record_tensor(value);
  lane_result.loss_terms.for_each(
      [&](CriterionKey, const torch::Tensor& value) { record_tensor(value); });
}

void TrainingLossReport::begin_attempt() {
  values_ = torch::Tensor{};
}

void TrainingLossReport::accumulate(CriterionResult terms) {
  // One scalar per criterion term, independent of logical K; never keep a
  // graph. Batch the device selection instead of launching kernels per term.
  torch::NoGradGuard no_grad;
  const auto count = terms.size();
  if (terms_.empty()) {
    terms_.reserve(count);
    incoming_.reserve(count);
    terms.for_each([&](CriterionKey key, const torch::Tensor&) { terms_.push_back(key); });
  }
  if (count != terms_.size())
    throw std::logic_error("training criterion report schema changed within an attempt");
  incoming_.clear();
  std::size_t index = 0;
  terms.for_each([&](CriterionKey key, const torch::Tensor& value) {
    if (key != terms_[index++])
      throw std::logic_error("training criterion report term changed within an attempt");
    incoming_.push_back(value);
  });
  if (incoming_.empty())
    return;
  auto incoming = torch::stack(incoming_);
  incoming_.clear();
  // The first nonfinite value survives later healthy contributions. Nothing
  // crosses to the host until the globally agreed failure/overflow path.
  values_ = values_.defined() ? torch::where(torch::isfinite(values_), incoming, values_)
                              : std::move(incoming);
}

std::string TrainingLossReport::details(const std::vector<torch::Tensor>& parameters,
                                        const std::vector<std::string>& parameter_names) const {
  std::ostringstream report;
  bool wrote_loss = false;
  if (values_.defined()) {
    const auto host = values_.to(torch::kCPU, torch::kFloat64).contiguous();
    const auto* values = host.const_data_ptr<double>();
    // External diagnostic order remains lexical, independently of tensor/weight
    // order. Rendering and sorting happen only on this failure boundary.
    std::vector<std::pair<std::string, double>> nonfinite;
    for (std::size_t index = 0; index < terms_.size(); ++index)
      if (!std::isfinite(values[index]))
        nonfinite.emplace_back(criterion_external_name(terms_[index]), values[index]);
    std::ranges::sort(nonfinite, {}, &std::pair<std::string, double>::first);
    for (const auto& [name, value] : nonfinite) {
      report << (wrote_loss ? ", " : " nonfinite_losses=[") << name << "=" << value;
      wrote_loss = true;
    }
  }
  if (wrote_loss)
    report << "]";
  for (size_t index = 0; index < parameters.size(); ++index) {
    const auto& param = parameters[index];
    if (param.defined() && !torch::isfinite(param).all().item<bool>()) {
      report << " nonfinite_param=" << parameter_names[index];
      break;
    }
    if (param.grad().defined() && !torch::isfinite(param.grad()).all().item<bool>()) {
      report << " nonfinite_grad=" << parameter_names[index];
      break;
    }
  }
  return report.str();
}

std::runtime_error TrainingLossReport::failure(const std::vector<torch::Tensor>& parameters,
                                               const std::vector<std::string>& names) const {
  return std::runtime_error(
      "non-finite RF-DETR loss or gradients encountered during native training" +
      details(parameters, names));
}

namespace {
/// Constructs a device replica with matching layout and values, optionally retaining bindings and
/// ordered gradient leaves.
std::shared_ptr<NativeRfDetrModel> make_replica(const NativeRfDetrModel& model, int device_id,
                                                const TrainingTensors& source,
                                                TrainLaneContext* lane = nullptr,
                                                std::span<const std::string> names = {}) {
  auto replica =
      std::make_shared<NativeRfDetrModel>(model.config(), model.class_layout()->record());
  replica->to(torch_cuda::cuda_device(device_id));
  replica->train();
  auto destination = model_tensors(*replica);
  TrainLaneWeights::bind(source, destination, lane ? &lane->weights : nullptr);
  replica->replicate_training_supervision_runtime_from(model);
  if (lane)
    lane->select_gradients(destination.parameters, names);
  return replica;
}
}  // namespace

std::shared_ptr<NativeRfDetrModel> make_train_lane_model(NativeRfDetrModel& model, int device_id) {
  return make_replica(model, device_id, model_tensors(model));
}

/// Returns the first named running-statistics buffer, or empty if none is present.
std::optional<std::string> first_running_stats_buffer_name(NativeRfDetrModel& model) {
  for (const auto& item : model.named_buffers(true)) {
    if (detail::contains_batch_norm_field(item.key()))
      return item.key();
  }
  return std::nullopt;
}

void ensure_train_lane_model_supported(NativeRfDetrModel& model, int train_lane_count) {
  if (train_lane_count <= 1) {
    return;
  }
  const auto running_stats = first_running_stats_buffer_name(model);
  if (running_stats.has_value()) {
    throw std::runtime_error(
        "parallel RF-DETR train --lanes requires a model without running-stat buffers; found " +
        *running_stats);
  }
}

/// Owns per-lane workers, retained contexts and the single pending annotation preparation.
struct TrainingLanes::Impl {
  /// Optional borrowed trace settings that must outlive lane jobs.
  const TrainingRunObservation* observation = nullptr;
  /// Reports admitted worker errors to the trajectory's failure handler.
  std::function<void(std::exception_ptr)> failure;
  /// Orders retained replica refreshes after source updates.
  at::cuda::CUDAEvent source_ready;
  /// Stable contexts holding models and staging for each physical worker.
  std::deque<TrainLaneContext> lanes;
  /// Shared worker pool used for admitted jobs and annotation lookahead.
  std::shared_ptr<mmltk::common::concurrency::WorkerPool> pool;
  /// Borrowed training runtime supplying execution resources.
  RuntimeContext* runtime = nullptr;
  /// Borrowed loader used to obtain annotations for the next scheduled draw.
  mmltk::backend::data::DatasetLoader* loader = nullptr;
  /// Current augmentation policy for planning prospective donors.
  GpuAugmentationConfig augmentation;
  /// Images per global microbatch before rank slicing.
  std::size_t global_batch = 0;

  /// Tracks asynchronous annotation work and its deferred outcome for the next admission.
  struct Preparation {
    /// Handle for joining the outstanding preparation task.
    std::future<void> work;
    /// Cancellation source scoped to the current prospective read.
    std::stop_source stop{std::nostopstate};
    /// Deferred enqueue or preparation exception surfaced only at admission.
    std::exception_ptr failure;
    /// Retained index schedule identifying the prospective draw.
    std::shared_ptr<const data::DatasetIndexSchedule> schedule;
    /// Annotation-only batch checked against the later pixel checkout.
    data::Batch batch;
    /// Borrowed donor history whose prospective update is discarded on cancellation.
    TrainingDonorHistory* history = nullptr;
    /// Destination lane whose input scratch the job reserves.
    std::size_t lane = 0;
    /// Epoch required to match when the prepared draw is consumed.
    int epoch = 0;
    /// Worker rank required to match when the prepared draw is consumed.
    int rank = 0;
    /// Logical draw index checked before adopting prepared annotations.
    std::uint64_t microbatch = 0;

    /// Joins submitted work and retains any exception for subsequent admission.
    void join() noexcept {
      if (!work.valid())
        return;
      try {
        work.get();
      } catch (...) {
        failure = std::current_exception();
      }
    }

    /// Clears an adopted draw or cancels and joins an unadmitted one before discarding donor
    /// changes.
    void consume(bool adopted) noexcept {
      if (!adopted) {
        stop.request_stop();
        join();
        if (history)
          history->discard();
      }
      *this = {};
    }
  };

  /// Single prospective draw retained until adoption or cancellation.
  Preparation next;

  /// Prevents further submission once lane retirement begins.
  bool closed = false;
};

TrainingLanes::TrainingLanes(const TrainRequest& options, RuntimeContext& train_runtime,
                             mmltk::backend::data::DatasetLoader& train_loader,
                             std::shared_ptr<NativeRfDetrModel> model_owner,
                             const std::vector<std::string>& all_param_names, int train_lane_count,
                             std::size_t local_batch,
                             const mmltk::frameworks::gpu::DeviceContext& augmentation_context,
                             std::function<void(std::exception_ptr)> failure,
                             std::shared_ptr<mmltk::common::concurrency::WorkerPool> workers,
                             const TrainingRunObservation* observation)
    : impl_(std::make_shared<Impl>()) {
  auto& model = *model_owner;
  impl_->observation = observation;
  impl_->failure = std::move(failure);
  impl_->runtime = &train_runtime;
  impl_->loader = &train_loader;
  impl_->augmentation = options.gpu_augmentation;
  impl_->global_batch = options.batch_size;
  auto& train_lane_pool = impl_->pool;
  auto& train_lanes = impl_->lanes;
  try {
    if (!local_batch) {
      train_lanes.emplace_back(
          torch_cuda::get_priority_cuda_stream(
              options.device_id, mmltk::frameworks::gpu::current_cuda_highest_stream_priority()),
          1);
      train_lanes.back().model = model_owner;
      train_lanes.back().select_gradients(model.named_parameters(true), all_param_names);
      return;
    }
    train_lane_pool = workers
                          ? std::move(workers)
                          : std::make_shared<mmltk::common::concurrency::WorkerPool>(
                                static_cast<size_t>(train_lane_count), train_runtime.lane_cpus(),
                                "rfdtrtlane", 0U, &train_runtime.execution().placement, false);
    for (int lane_index = 0; lane_index < train_lane_count; ++lane_index) {
      train_lanes.emplace_back(
          torch_cuda::get_priority_cuda_stream(
              options.device_id, mmltk::frameworks::gpu::current_cuda_highest_stream_priority()),
          target_staging_depth(options.grad_accum_steps));
    }
    const auto source = train_lane_count > 1 ? std::optional{model_tensors(model)} : std::nullopt;
    for (auto& lane : train_lanes) {
      lane.input.donors.reserve(local_batch);
      lane.input.augmenter = std::make_unique<GpuBatchAugmenter>(
          options.gpu_augmentation, static_cast<std::int64_t>(local_batch),
          static_cast<int>(train_loader.image_height()),
          static_cast<int>(train_loader.image_width()), augmentation_context);
      if (!source) {
        lane.model = model_owner;
        lane.select_gradients(model.named_parameters(true), all_param_names);
      } else
        lane.model = make_replica(model, options.device_id, *source, &lane, all_param_names);
      (*lane.model)
          .configure_supervision_timing(SupervisionTimingSetup{
            mmltk::backend::ml::cuda::cuda_device(options.device_id),
            static_cast<std::size_t>(derive_execution_facts(options, 0).microbatches_per_attempt),
            mmltk::common::logging::profile_enabled()});
      lane.model->optimize_for_inference(
          checked_cast<int>(local_batch,
                            "batch_size exceeds supported inference compilation range"),
          true, options.compilation_mode);
    }
  } catch (...) {
    retire();
    throw;
  }
}

TrainingLanes::~TrainingLanes() {
  retire();
}

NativeRfDetrModel& TrainingLanes::test_model(std::size_t lane) {
  return *impl_->lanes.at(lane).model;
}

void TrainingLanes::retire() noexcept {
  if (!impl_)
    return;
  impl_->closed = true;
  impl_->next.stop.request_stop();
  cudaError_t failure = cudaSuccess;
  if (impl_->pool) {
    try {
      impl_->pool->wait_idle();
    } catch (...) {
      failure = cudaErrorUnknown;
    }
  }
  try {
    settle_targets();
  } catch (...) {
    failure = cudaErrorUnknown;
  }
  impl_->pool.reset();
  for (const auto& lane : impl_->lanes) {
    try {
      torch_cuda::TorchCudaDeviceGuard device(lane.stream.device_index());
      const auto status = cudaStreamSynchronize(lane.stream.stream());
      if (failure == cudaSuccess)
        failure = status;
    } catch (...) {
      if (failure == cudaSuccess)
        failure = cudaErrorUnknown;
    }
  }
  if (failure != cudaSuccess)
    std::move(retirement_.lease)
        .Install(mmltk::frameworks::gpu::TerminalCudaCustody::Share(std::move(impl_)), failure);
}

void TrainingLanes::reconfigure(NativeRfDetrModel& source, const std::vector<std::string>& names,
                                const GpuAugmentationConfig& augmentation, int batch_size,
                                CompilationMode mode) {
  // Called only at a drained epoch boundary. Replicas and allocations are retained.
  settle_targets();
  impl_->augmentation = augmentation;
  impl_->source_ready.record(
      torch_cuda::getCurrentCUDAStream(impl_->lanes.front().stream.device_index()));
  const auto tensors = impl_->lanes.front().model.get() == &source
                           ? std::nullopt
                           : std::optional{model_tensors(source)};
  for (auto& lane : impl_->lanes) {
    impl_->source_ready.block(lane.stream);
    torch_cuda::TorchCudaStreamGuard stream_guard(lane.stream);
    if (tensors) {
      auto destination = model_tensors(*lane.model);
      lane.weights.refresh(*tensors, destination);
      lane.select_gradients(destination.parameters, names);
    } else {
      lane.weights = {};
      lane.select_gradients(source.named_parameters(true), names);
    }
    lane.model->invalidate_compilation();
    lane.model->optimize_for_inference(batch_size, true, mode);
    if (lane.input.augmenter)
      lane.input.augmenter->reconfigure(augmentation);
    lane.synced_parameter_version = std::numeric_limits<size_t>::max();
  }
}

void TrainingLanes::prepare_next(
    std::size_t lane_index, TrainingDonorHistory& history,
    std::shared_ptr<const mmltk::backend::data::DatasetIndexSchedule> schedule,
    TrainingRankSlice slice, std::uint64_t seed, int epoch, int rank, std::uint64_t microbatch,
    bool include_masks, std::optional<std::span<const TrainingDonorDescriptor>> planned_donors) {
  auto& p = *impl_;
  if (p.next.schedule || p.next.work.valid())
    throw std::logic_error("training already has a prepared draw");
  if (p.closed || !schedule || !slice.count || lane_index >= p.lanes.size() || !p.pool)
    throw std::logic_error("training lookahead requires a nonempty destination lane");
  p.next.stop = std::stop_source{};
  p.next.lane = lane_index;
  p.next.schedule = std::move(schedule);
  p.next.history = planned_donors ? nullptr : &history;
  p.next.epoch = epoch;
  p.next.rank = rank;
  p.next.microbatch = microbatch;
  const auto notify_failure = [](const PreparationObserver& observer,
                                 std::exception_ptr failure) noexcept {
    if (!observer)
      return;
    try {
      observer(nullptr, 0, std::move(failure));
    } catch (...) {
    }
  };
  // All preparation failures, including admission to the worker, are retained
  // until this draw is admitted. No peer failure callback runs in this job.
  try {
    p.next.work = p.pool->enqueue([&p, &history, lane_index, slice, seed, epoch, rank, microbatch,
                                   include_masks, planned_donors,
                                   completed = preparation_completed_, notify_failure] {
      auto& lane = p.lanes[lane_index];
      bool observer_called = false;
      try {
        std::lock_guard scratch(lane.input);
        if (p.next.stop.stop_requested())
          return;
        if (lane.input.prepared)
          throw std::logic_error("training input already has a prepared draw");
        ScopedRuntimeContext worker_scope(p.runtime, lane_index + 1);
        torch_cuda::TorchCudaDeviceGuard device_guard(lane.stream.device_index());
        torch_cuda::TorchCudaStreamGuard stream_guard(lane.stream);
        p.next.batch = p.loader->describe_batch(*p.next.schedule, microbatch, p.global_batch,
                                                slice.begin, slice.count);
        std::stop_callback cancel(p.next.batch.stop, [&] { p.next.stop.request_stop(); });
        p.next.batch.stop = p.next.stop.get_token();
        lane.input.donors.clear();
        if (p.augmentation.copy_paste_enabled()) {
          const auto donors = planned_donors
                                  ? *planned_donors
                                  : history.prepare_draw(*p.loader, *p.next.schedule, slice,
                                                         microbatch, p.augmentation);
          lane.input.donors.assign(donors.begin(), donors.end());
        }
        if (p.next.stop.stop_requested())
          return;
        prepare_training_input(lane, *p.loader, p.next.batch, seed, epoch, rank, microbatch,
                               include_masks);
        observer_called = true;
        if (completed)
          completed(&*lane.input.prepared, lane.input.targets.copy_stream_handle(), {});
      } catch (...) {
        if (!observer_called)
          notify_failure(completed, std::current_exception());
        throw;
      }
    });
  } catch (...) {
    // Retaining an enqueue failure must not allocate another promise while the
    // current optimizer attempt is still waiting for numerical completion.
    p.next.failure = std::current_exception();
    notify_failure(preparation_completed_, p.next.failure);
  }
}

void TrainingLanes::await_preparation() {
  auto& next = impl_->next;
  if (!next.schedule)
    throw std::logic_error("training has no prepared draw to admit");
  if (!next.work.valid() && !next.failure)
    throw std::logic_error("prepared training draw was already admitted");
  next.join();
  if (next.failure)
    std::rethrow_exception(next.failure);
  if (next.stop.stop_requested() && !impl_->lanes.at(next.lane).input.prepared)
    throw data::ReadCancelled{};
}

void TrainingLanes::require_prepared_batch(const mmltk::backend::data::Batch& batch,
                                           std::size_t lane_index, int epoch, int rank,
                                           std::uint64_t microbatch) const {
  const auto& p = *impl_;
  if (lane_index != p.next.lane || epoch != p.next.epoch || rank != p.next.rank ||
      microbatch != p.next.microbatch)
    throw std::logic_error("prepared training draw differs from admission");
  if (!p.next.schedule || p.next.work.valid() || p.next.failure ||
      !p.lanes[p.next.lane].input.prepared)
    throw std::logic_error("training preparation has not completed successfully");
  const auto& expected = p.next.batch;
  if (!batch.owner || !batch.has_images() || batch.source != expected.source ||
      batch.num_images != expected.num_images || batch.microbatch_key != expected.microbatch_key ||
      !std::ranges::equal(batch.draw_keys, expected.draw_keys) ||
      !std::ranges::equal(std::span{batch.image_indices, batch.num_images},
                          std::span{expected.image_indices, expected.num_images}))
    throw std::logic_error("acquired training batch differs from its prepared draw");
}

bool TrainingLanes::has_prepared() const noexcept {
  return impl_->next.schedule != nullptr;
}

void TrainingLanes::discard_prepared() {
  auto& p = *impl_;
  // A discarded prospective read was never admitted. Its failure cannot
  // replace the earlier attempt's outcome. Retire every actual consumer.
  p.next.consume(false);
  std::exception_ptr failure;
  for (auto& lane : p.lanes) {
    if (!lane.input.prepared)
      continue;
    try {
      torch_cuda::TorchCudaDeviceGuard device_guard(lane.stream.device_index());
      const auto copy_stream = torch_cuda::external_torch_cuda_stream(
          lane.input.targets.copy_stream_handle(), lane.stream.device_index());
      torch_cuda::TorchCudaStreamGuard stream_guard(copy_stream);
      TargetConsumerLease consumer(lane.input.targets, *lane.input.prepared,
                                   lane.stream.device_index());
      consumer.retire();
      lane.input.prepared.reset();
    } catch (...) {
      if (!failure)
        failure = std::current_exception();
    }
  }
  if (failure)
    std::rethrow_exception(failure);
}

std::future<TrainLaneResult> TrainingLanes::enqueue(
    DatasetBatchLease checkout, const mmltk::backend::ml::cuda::CudaEventPool::Lease* params_ready,
    std::size_t admitted_microbatches, double gradient_scale, size_t parameter_version,
    const DetectionConfig& detection_config, int device_id, std::uint64_t seed, int epoch, int rank,
    std::uint64_t augmentation_sequence, bool amp_enabled, at::ScalarType autocast_dtype,
    TrainingSupervisionRoute route, std::shared_ptr<TrainingTargetCounts> normalizer,
    TrainingGradientReducer& reducer, std::size_t lane_index,
    std::span<const TrainingDonorDescriptor> donors, bool synchronized_normalization) {
  if (impl_->closed || !impl_->pool)
    throw std::logic_error("training lane admission is closed");
  auto& lane = impl_->lanes.at(lane_index);
  auto& loader = *impl_->loader;
  const auto& admitted_batch = checkout.batch(loader);
  if (impl_->next.schedule)
    require_prepared_batch(admitted_batch, lane_index, epoch, rank, augmentation_sequence);
  std::unique_lock reservation(lane.input);
  if (!lane.input.prepared)
    lane.input.donors.assign(donors.begin(), donors.end());
  auto& lane_pool = *impl_->pool;
  auto submitted = lane_pool.enqueue([this, failure = impl_->failure, runtime = impl_->runtime,
                                      &loader, &lane, submitted_checkout = std::move(checkout),
                                      params_ready, admitted_microbatches, gradient_scale,
                                      parameter_version, &detection_config, device_id, seed, epoch,
                                      rank, augmentation_sequence, amp_enabled, autocast_dtype,
                                      route, normalizer = std::move(normalizer), &reducer,
                                      lane_index, synchronized_normalization,
                                      reservation = std::move(reservation)]() mutable {
    // The packaged callable can outlive its invocation. Keep the checkout on
    // the worker stack through first-error publication and release it on return.
    auto lease = std::move(submitted_checkout);
    try {
      auto scratch = std::move(reservation);
      const auto& batch = lease.batch(loader);
      ScopedRuntimeContext worker_scope(runtime, lane_index + 1);
      torch_cuda::TorchCudaDeviceGuard device_guard(torch_cuda::checked_device_index(device_id));
      torch_cuda::TorchCudaStreamGuard stream_guard(lane.stream);
      lease.Handoff(reinterpret_cast<std::uintptr_t>(lane.stream.stream()));
      torch::Tensor normalized;
      PreparedTargets prepared;
      std::optional<TargetConsumerLease> target_consumer;
      try {
        if (!lane.input.prepared)
          prepare_training_input(lane, loader, batch, seed, epoch, rank, augmentation_sequence,
                                 detection_config.include_masks);
        prepared = std::move(*lane.input.prepared);
        lane.input.prepared.reset();
        target_consumer.emplace(lane.input.targets, prepared, device_id);
        {
          mmltk::common::logging::ScopedProfile profile_augment{"rfdetr.train.parallel.augment"};
          mmltk::common::logging::ScopedProfile profile_augmentation{
            "benchmark.rfdetr.train.augmentation"};
          normalized = lane.input.augmenter->run_prepared(batch, &loader, lane.input.donors);
        }
      } catch (const data::ReadCancelled&) {
        if (!batch.stop.stop_requested())
          throw;
        if (target_consumer)
          target_consumer->retire();
        lease.Release();
        normalizer->publish(lane_index, 0);
        TrainLaneResult cancelled{};
        cancelled.read_cancelled = true;
        return cancelled;
      }
      const auto target_count = prepared_target_count(prepared);
      if (before_count_publication_)
        before_count_publication_(lane_index);
      normalizer->publish(lane_index, target_count);
      lease.AdoptOrderedConsumer(
          reinterpret_cast<std::uintptr_t>(lane.input.augmenter->prepare_batch_consumer()));
      static_cast<void>(lane.input.augmenter->finish_batch(batch));
      lease.Release();
      if (!lane.model) {
        throw std::runtime_error("parallel RF-DETR train lane is missing its model replica");
      }
      if (lane.synced_parameter_version != parameter_version) {
        if (params_ready) {
          params_ready->wait(reinterpret_cast<std::uintptr_t>(lane.stream.stream()),
                             "wait for parallel train parameter readiness");
        }
        torch::NoGradGuard no_grad;
        lane.weights.copy_version();
        lane.synced_parameter_version = parameter_version;
      }
      (*lane.model).train();
      torch::Tensor detached_loss;
      torch::Tensor detached_class_loss;
      torch::Tensor detached_box_loss;
      TrainingScalarPacket::Tensors scalar_values;
      DetectionStatisticsPacket::Tensors statistics;
      CriterionResult loss_terms;
      {
        RoutedTrainingLoss loss_result;
        auto& lane_owner = (*lane.model);
        SupervisionTimingLease step_timing(lane_owner, route_is_active(route),
                                           SupervisionTimingLease::Kind::Step);
        const TrainingStep step(admitted_microbatches, gradient_scale, amp_enabled, autocast_dtype);
        step.forward([&] {
          // A synchronized layer must follow its global target count. On the
          // ordinary path the count still overlaps the entire forward pass.
          std::optional<DeviceLossNormalizer> global_count;
          if (synchronized_normalization)
            global_count.emplace(normalizer->consume(lane_index, lane.stream.stream()));
          ModelOutputs outputs;
          if (route_uses_denoising(route)) {
            mmltk::common::logging::ScopedProfile profile_rfdetr_train_parallel_targets_handoff{
              "rfdetr.train.parallel.targets_handoff"};
            target_consumer->handoff();
            outputs = (*lane.model)
                          .forward_with_denoising(
                              NestedTensor{normalized, prepared.nested_mask}, prepared,
                              TrainingStepIdentity{seed, static_cast<std::uint64_t>(epoch),
                                                   static_cast<std::uint32_t>(rank),
                                                   augmentation_sequence});
          } else {
            mmltk::common::logging::ScopedProfile profile_rfdetr_train_parallel_forward{
              "rfdetr.train.parallel.forward"};
            outputs =
                route_uses_match_free(route)
                    ? (*lane.model)
                          .forward_for_match_free(NestedTensor{normalized, prepared.nested_mask})
                    : (*lane.model).forward(NestedTensor{normalized, prepared.nested_mask}, true);
          }
          if (!route_uses_denoising(route)) {
            mmltk::common::logging::ScopedProfile profile_rfdetr_train_parallel_targets_handoff{
              "rfdetr.train.parallel.targets_handoff"};
            target_consumer->handoff();
          }
          if (!global_count)
            global_count.emplace(normalizer->consume(lane_index, lane.stream.stream()));
          const auto* observation = impl_->observation;
          const bool trace = observation && observation->update_trace_limit &&
                             !observation->update_trace_directory.empty() &&
                             parameter_version <= observation->update_trace_limit;
          std::vector<MaskLossObservation> masks;
          SupervisionTimingLease criterion_timing(lane_owner, route_is_active(route),
                                                  SupervisionTimingLease::Kind::Criterion);
          loss_result =
              compute_routed_training_loss(*lane.model, route, outputs, prepared, *global_count,
                                           detection_config, trace ? &masks : nullptr);
          criterion_timing.finish();
          // Include the forward immediately following the last traced update.
          // Disabled observation neither visits nor transfers tensors.
          if (trace) {
            const auto name = "lane-" + std::to_string(seed) + "-" + std::to_string(rank) + "-" +
                              std::to_string(epoch) + "-" + std::to_string(augmentation_sequence) +
                              ".pt";
            write_lane_trace(std::filesystem::path(observation->update_trace_directory) / name,
                             normalized, prepared, outputs, loss_result.ordinary_terms, masks);
          }
        });
        {
          mmltk::common::logging::ScopedProfile profile_rfdetr_train_parallel_grad{
            "rfdetr.train.parallel.grad"};
          reducer.arm(lane_index);
          // Hooks retain each produced tensor until its bucket accumulation has been
          // enqueued. The returned autograd inventory is never transported to main.
          static_cast<void>(step.gradients(loss_result.total, lane.grad_params));
          reducer.collect(lane_index);
          runtime->matcher_workspace().complete_assignments(lane.stream.stream());
        }
        target_consumer->retire();
        step_timing.finish();
        detached_loss = loss_result.total.detach();
        detached_class_loss = loss_result.classification.detach();
        detached_box_loss = loss_result.box.detach();
        scalar_values = std::move(loss_result.scalars);
        statistics = std::move(loss_result.statistics);
        loss_terms = std::move(loss_result.ordinary_terms);
        loss_terms.for_each([](CriterionKey, torch::Tensor& value) { value = value.detach(); });
      }
      lane.ready.record(lane.stream);
      scratch.unlock();
      return TrainLaneResult{
        std::move(detached_loss),
        std::move(detached_class_loss),
        std::move(detached_box_loss),
        std::move(scalar_values),
        std::move(statistics),
        std::move(loss_terms),
        &lane.ready,
      };
    } catch (...) {
      if (failure) {
        try {
          failure(std::current_exception());
        } catch (...) {
        }
      }
      normalizer->fail(std::current_exception());
      reducer.abort(std::current_exception());
      throw;
    }
  });
  if (impl_->next.schedule)
    impl_->next.consume(true);
  return submitted;
}

void TrainingLanes::settle(TrainLaneResult& result, int device_id) {
  wait_for_lane_result(result, device_id);
  record_lane_result_on_current_stream(result, device_id);
}

std::vector<std::vector<torch::Tensor>> TrainingLanes::gradient_leaves() const {
  std::vector<std::vector<torch::Tensor>> leaves;
  leaves.reserve(impl_->lanes.size());
  for (const auto& lane : impl_->lanes)
    leaves.push_back(lane.grad_params);
  return leaves;
}

void TrainingLanes::harvest_timing() {
  for (auto& lane : impl_->lanes)
    static_cast<void>(lane.model->harvest_supervision_timing());
}

void TrainingLanes::settle_targets() {
  std::exception_ptr failure;
  try {
    discard_prepared();
  } catch (...) {
    failure = std::current_exception();
  }
  for (auto& lane : impl_->lanes) {
    try {
      lane.input.targets.wait_for_pending_copy();
    } catch (...) {
      if (!failure)
        failure = std::current_exception();
    }
  }
  if (failure)
    std::rethrow_exception(failure);
}
}  // namespace mmltk::backend::models::rfdetr
