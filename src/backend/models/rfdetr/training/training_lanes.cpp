#include <stop_token>
#include "detail/training_step.h"
#include "training_observation.h"
#include "src/backend/ml/cuda/torch_cuda_utils.h"
#include "detail/training_lanes.h"
#include "detail/training_data_plan.h"
#include "detail/target_builder_private.h"
#include "detail/gpu_augment_private.h"
#include "src/backend/models/rfdetr/core/dataset_batch_lease.h"
#include "src/backend/models/rfdetr/core/batch_norm_layer.h"
#include <deque>
#include <limits>
#include "src/backend/models/rfdetr/core/detection_ops.h"
#include "src/backend/models/rfdetr/core/detail/detection_sampling.h"
#include "src/backend/models/rfdetr/core/detail/matcher_workspace.h"
#include "src/frameworks/gpu/cuda/cuda_priority.h"
#include <torch/csrc/autograd/autograd.h>
#include <ATen/ops/_foreach_copy.h>
#include <algorithm>
#include "src/common/math/checked_arithmetic.h"
#include <stdexcept>
#include <sstream>
#include <mutex>
#include <semaphore>
#include <cmath>
#include <filesystem>
#include <torch/serialize.h>
import mmltk.common.logging.profile_utils;
namespace mmltk::backend::models::rfdetr {
using mmltk::common::math::checked_cast;
// A reservation crosses from the submitting thread to the lane worker. The
// next annotation job can claim these buffers after the host finishes queuing
// their consumers. Target staging events still govern physical GPU reuse.
class TrainLaneInput final {
public:
 explicit TrainLaneInput(std::size_t depth) : targets(depth) {}
 void lock() { available_.acquire(); }
 void unlock() noexcept { available_.release(); }
 std::unique_ptr<GpuBatchAugmenter> augmenter;
 TargetScratch targets;
 std::vector<TrainingDonorDescriptor> donors;
 std::optional<PreparedTargets> prepared;

private:
 std::binary_semaphore available_{1};
};
struct TrainLaneContext {
 TrainLaneContext(torch_cuda::TorchCudaStream lane_stream, const std::size_t staging_depth) : stream(std::move(lane_stream)), input(staging_depth) {}
 torch_cuda::TorchCudaStream stream;
 at::cuda::CUDAEvent ready;
 TrainLaneInput input;
 std::shared_ptr<NativeRfDetrModel> model;
 std::vector<torch::Tensor> grad_params;
 std::vector<torch::Tensor> copy_sources, copy_destinations;
 size_t synced_parameter_version = std::numeric_limits<size_t>::max();
};
namespace {
template <class Packet>
void archive_trace_packet(torch::serialize::OutputArchive& archive, const char* name, const Packet& packet) {
 torch::serialize::OutputArchive tensors;
 std::size_t index = 0;
 visit_tensor_packet(packet, [&](const torch::Tensor& value) {
  const auto key = "tensor_" + std::to_string(index++);
  if (value.defined()) tensors.write(key, value.detach().cpu());
 });
 archive.write(name, tensors);
}
void write_lane_trace(const std::filesystem::path& path, const torch::Tensor& normalized, const PreparedTargets& targets, const ModelOutputs& outputs, const CriterionResult& terms,
 const std::vector<MaskLossObservation>& masks) {
 torch::serialize::OutputArchive archive;
 archive.write("normalized", normalized.detach().cpu());
 archive.write("microbatch_key", c10::IValue(std::to_string(targets.microbatch_key)));
 archive_trace_packet(archive, "targets", targets);
 archive_trace_packet(archive, "outputs", outputs);
 archive_trace_packet(archive, "masks", masks);
 torch::serialize::OutputArchive losses;
 terms.for_each([&](CriterionKey key, const torch::Tensor& value) { losses.write(criterion_external_name(key), value.detach().cpu()); });
 archive.write("losses", losses);
 std::filesystem::create_directories(path.parent_path());
 archive.save_to(path.string());
}
void prepare_training_input(TrainLaneContext& lane, const mmltk::backend::data::DatasetLoader& loader, const mmltk::backend::data::Batch& batch, std::uint64_t seed, int epoch, int rank,
 std::uint64_t sequence, bool include_masks) {
 if (!lane.input.augmenter) throw std::runtime_error("parallel RF-DETR train lane is missing its GPU augmenter");
 {
  mmltk::common::logging::ScopedProfile profile_augment{"rfdetr.train.parallel.augment"};
  mmltk::common::logging::ScopedProfile profile_augmentation{"benchmark.rfdetr.train.augmentation"};
  lane.input.augmenter->prepare(batch, seed, epoch, rank, sequence, &loader, lane.input.donors);
 }
 {
  mmltk::common::logging::ScopedProfile profile_targets{"rfdetr.train.parallel.targets"};
  const auto& config = lane.model->config();
  lane.input.prepared = build_targets(batch, loader.image_height(), loader.image_width(), include_masks, include_masks, lane.stream.device_index(), lane.input.targets, "train", config.num_queries,
   config.training_supervision, static_cast<int>(lane.model->class_layout()->catalog()->size()), &lane.input.augmenter->batch_plan());
 }
}
}  // namespace
std::optional<mmltk::backend::ml::cuda::CudaEventPool::Lease> record_current_stream_event(mmltk::backend::ml::cuda::CudaEventPool& event_pool, const int device_id, const char* context) {
 return event_pool.record(reinterpret_cast<std::uintptr_t>(torch_cuda::current_torch_cuda_stream_object(torch_cuda::checked_device_index(device_id)).stream()), context);
}
void wait_for_lane_result(TrainLaneResult& lane_result, int device_id) {
 if (!lane_result.ready_event) { throw std::runtime_error("parallel RF-DETR train result is missing a completion event"); }
 lane_result.ready_event->block(torch_cuda::current_torch_cuda_stream_object(torch_cuda::checked_device_index(device_id)));
 lane_result.ready_event = nullptr;
}
void record_lane_result_on_current_stream(const TrainLaneResult& lane_result, int device_id) {
 const auto stream = torch_cuda::current_torch_cuda_stream_object(torch_cuda::checked_device_index(device_id));
 const auto record_tensor = [&stream](const torch::Tensor& value) {
  if (value.defined() && value.device().is_cuda()) { value.record_stream(stream); }
 };
 record_tensor(lane_result.loss);
 record_tensor(lane_result.class_loss);
 record_tensor(lane_result.box_loss);
 for (const auto& scalar : lane_result.scalars) record_tensor(scalar);
 for (const auto& value : lane_result.statistics) record_tensor(value);
 lane_result.loss_terms.for_each([&](CriterionKey, const torch::Tensor& value) { record_tensor(value); });
}
void TrainingLossReport::begin_attempt() { values_ = torch::Tensor{}; }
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
 if (count != terms_.size()) throw std::logic_error("training criterion report schema changed within an attempt");
 incoming_.clear();
 std::size_t index = 0;
 terms.for_each([&](CriterionKey key, const torch::Tensor& value) {
  if (key != terms_[index++]) throw std::logic_error("training criterion report term changed within an attempt");
  incoming_.push_back(value);
 });
 if (incoming_.empty()) return;
 auto incoming = torch::stack(incoming_);
 incoming_.clear();
 // The first nonfinite value survives later healthy contributions. Nothing
 // crosses to the host until the globally agreed failure/overflow path.
 values_ = values_.defined() ? torch::where(torch::isfinite(values_), incoming, values_) : std::move(incoming);
}
std::string TrainingLossReport::details(const std::vector<torch::Tensor>& parameters, const std::vector<std::string>& parameter_names) const {
 std::ostringstream report;
 bool wrote_loss = false;
 if (values_.defined()) {
  const auto host = values_.to(torch::kCPU, torch::kFloat64).contiguous();
  const auto* values = host.const_data_ptr<double>();
  // External diagnostic order remains lexical, independently of tensor/weight
  // order. Rendering and sorting happen only on this failure boundary.
  std::vector<std::pair<std::string, double>> nonfinite;
  for (std::size_t index = 0; index < terms_.size(); ++index)
   if (!std::isfinite(values[index])) nonfinite.emplace_back(criterion_external_name(terms_[index]), values[index]);
  std::ranges::sort(nonfinite, {}, &std::pair<std::string, double>::first);
  for (const auto& [name, value] : nonfinite) {
   report << (wrote_loss ? ", " : " nonfinite_losses=[") << name << "=" << value;
   wrote_loss = true;
  }
 }
 if (wrote_loss) report << "]";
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
std::runtime_error TrainingLossReport::failure(const std::vector<torch::Tensor>& parameters, const std::vector<std::string>& names) const {
 return std::runtime_error("non-finite RF-DETR loss or gradients encountered during native training" + details(parameters, names));
}
void copy_module_state(NativeRfDetrModel& destination, const NativeRfDetrModel& source) {
 torch::NoGradGuard no_grad;
 auto destination_parameters = destination.named_parameters(true);
 for (const auto& item : source.named_parameters(true)) {
  auto* target = destination_parameters.find(item.key());
  if (target == nullptr) { throw std::runtime_error("parallel RF-DETR lane is missing parameter: " + item.key()); }
  target->copy_(item.value());
  target->requires_grad_(item.value().requires_grad());
 }
 auto destination_buffers = destination.named_buffers(true);
 for (const auto& item : source.named_buffers(true)) {
  auto* target = destination_buffers.find(item.key());
  if (target == nullptr) { throw std::runtime_error("parallel RF-DETR lane is missing buffer: " + item.key()); }
  target->copy_(item.value());
 }
}
std::shared_ptr<NativeRfDetrModel> make_train_lane_model(NativeRfDetrModel& model, int device_id) {
 auto lane_model = std::make_shared<NativeRfDetrModel>(model.config(), model.class_layout()->record());
 auto& lane_module = (*lane_model);
 lane_module.to(mmltk::backend::ml::cuda::cuda_device(device_id));
 lane_module.train();
 copy_module_state(lane_module, (model));
 (*lane_model).replicate_training_supervision_runtime_from((model));
 return lane_model;
}
std::vector<torch::Tensor> lane_grad_parameters(const NativeRfDetrModel& lane_model, const std::vector<std::string>& parameter_names) {
 const auto named_parameters = lane_model.named_parameters(true);
 std::vector<torch::Tensor> parameters;
 parameters.reserve(parameter_names.size());
 for (const auto& name : parameter_names) {
  auto* tensor = named_parameters.find(name);
  if (tensor == nullptr) { throw std::runtime_error("parallel RF-DETR lane is missing trainable parameter: " + name); }
  parameters.push_back(*tensor);
 }
 return parameters;
}
std::optional<std::string> first_running_stats_buffer_name(NativeRfDetrModel& model) {
 for (const auto& item : model.named_buffers(true)) {
  if (detail::contains_batch_norm_field(item.key())) return item.key();
 }
 return std::nullopt;
}
void ensure_train_lane_model_supported(NativeRfDetrModel& model, int train_lane_count) {
 if (train_lane_count <= 1) { return; }
 const auto running_stats = first_running_stats_buffer_name(model);
 if (running_stats.has_value()) { throw std::runtime_error("parallel RF-DETR train --lanes requires a model without running-stat buffers; found " + *running_stats); }
}
struct TrainingLanes::Impl {
 const TrainingRunObservation* observation = nullptr;
 std::function<void(std::exception_ptr)> failure;
 at::cuda::CUDAEvent source_ready;
 std::deque<TrainLaneContext> lanes;
 std::shared_ptr<mmltk::common::concurrency::WorkerPool> pool;
 RuntimeContext* runtime = nullptr;
 mmltk::backend::data::DatasetLoader* loader = nullptr;
 GpuAugmentationConfig augmentation;
 std::size_t global_batch = 0;
 std::future<void> preparation;
 std::stop_source preparation_stop{std::nostopstate};
 std::exception_ptr preparation_failure;
 std::shared_ptr<const mmltk::backend::data::DatasetIndexSchedule> prepared_schedule;
 mmltk::backend::data::Batch prepared_batch;
 TrainingDonorHistory* prepared_history = nullptr;
 std::size_t prepared_lane = 0;
 int prepared_epoch = 0, prepared_rank = 0;
 std::uint64_t prepared_microbatch = 0;
};
TrainingLanes::TrainingLanes(const TrainRequest& options, RuntimeContext& train_runtime, mmltk::backend::data::DatasetLoader& train_loader, std::shared_ptr<NativeRfDetrModel> model_owner,
 const std::vector<std::string>& all_param_names, int train_lane_count, std::size_t local_batch, const mmltk::frameworks::gpu::DeviceContext& augmentation_context,
 std::function<void(std::exception_ptr)> failure, std::shared_ptr<mmltk::common::concurrency::WorkerPool> workers, const TrainingRunObservation* observation)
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
   train_lanes.emplace_back(torch_cuda::get_priority_cuda_stream(options.device_id, mmltk::frameworks::gpu::current_cuda_highest_stream_priority()), 1);
   train_lanes.back().model = model_owner;
   train_lanes.back().grad_params = lane_grad_parameters(model, all_param_names);
   return;
  }
  train_lane_pool =
   workers ? std::move(workers)
           : std::make_shared<mmltk::common::concurrency::WorkerPool>(static_cast<size_t>(train_lane_count), train_runtime.lane_cpus(), "rfdtrtlane", 0U, &train_runtime.execution().placement, false);
  for (int lane_index = 0; lane_index < train_lane_count; ++lane_index) {
   train_lanes.emplace_back(torch_cuda::get_priority_cuda_stream(options.device_id, mmltk::frameworks::gpu::current_cuda_highest_stream_priority()), target_staging_depth(options.grad_accum_steps));
  }
  for (auto& lane : train_lanes) {
   lane.input.donors.reserve(local_batch);
   lane.input.augmenter = std::make_unique<GpuBatchAugmenter>(
    options.gpu_augmentation, static_cast<std::int64_t>(local_batch), static_cast<int>(train_loader.image_height()), static_cast<int>(train_loader.image_width()), augmentation_context);
   lane.model = train_lane_count == 1 ? model_owner : make_train_lane_model(model, options.device_id);
   if (train_lane_count > 1) {
    const auto append = [&](const auto& source, const auto& destination) {
     for (const auto& item : source) {
      lane.copy_sources.push_back(item.value());
      lane.copy_destinations.push_back(destination[item.key()]);
     }
    };
    append(model.named_parameters(true), lane.model->named_parameters(true));
    append(model.named_buffers(true), lane.model->named_buffers(true));
   }
   (*lane.model)
    .configure_supervision_timing(SupervisionTimingSetup{
     mmltk::backend::ml::cuda::cuda_device(options.device_id), static_cast<std::size_t>(derive_execution_facts(options, 0).microbatches_per_attempt), mmltk::common::logging::profile_enabled()
    });
   lane.model->optimize_for_inference(checked_cast<int>(local_batch, "batch_size exceeds supported inference compilation range"), true, options.compilation_mode);
   lane.grad_params = lane_grad_parameters(*lane.model, all_param_names);
  }
 } catch (...) {
  retire();
  throw;
 }
}
TrainingLanes::~TrainingLanes() { retire(); }
NativeRfDetrModel& TrainingLanes::test_model(std::size_t lane) { return *impl_->lanes.at(lane).model; }
void TrainingLanes::retire() noexcept {
 if (!impl_) return;
 impl_->preparation_stop.request_stop();
 if (impl_->pool) {
  try {
   impl_->pool->wait_idle();
  } catch (...) {}
 }
 try {
  discard_prepared();
 } catch (...) {}
 impl_->pool.reset();
 cudaError_t failure = cudaSuccess;
 for (const auto& lane : impl_->lanes) {
  try {
   torch_cuda::TorchCudaDeviceGuard device(lane.stream.device_index());
   const auto status = cudaStreamSynchronize(lane.stream.stream());
   if (failure == cudaSuccess) failure = status;
  } catch (...) {
   if (failure == cudaSuccess) failure = cudaErrorUnknown;
  }
 }
 if (failure != cudaSuccess) std::move(terminal_).Install(mmltk::frameworks::gpu::TerminalCudaCustody::Share(std::move(impl_)), failure);
}
void TrainingLanes::reconfigure(NativeRfDetrModel& source, const std::vector<std::string>& names, const GpuAugmentationConfig& augmentation, int batch_size, CompilationMode mode) {
 // Called only at a drained epoch boundary. Replicas and allocations are retained.
 settle_targets();
 impl_->augmentation = augmentation;
 impl_->source_ready.record(torch_cuda::getCurrentCUDAStream(impl_->lanes.front().stream.device_index()));
 for (auto& lane : impl_->lanes) {
  impl_->source_ready.block(lane.stream);
  torch_cuda::TorchCudaStreamGuard stream_guard(lane.stream);
  copy_module_state(*lane.model, source);
  lane.grad_params = lane_grad_parameters(*lane.model, names);
  lane.model->invalidate_compilation();
  lane.model->optimize_for_inference(batch_size, true, mode);
  if (lane.input.augmenter) lane.input.augmenter->reconfigure(augmentation);
  lane.synced_parameter_version = std::numeric_limits<size_t>::max();
 }
}
void TrainingLanes::prepare_next(std::size_t lane_index, TrainingDonorHistory& history, std::shared_ptr<const mmltk::backend::data::DatasetIndexSchedule> schedule, TrainingRankSlice slice,
 std::uint64_t seed, int epoch, int rank, std::uint64_t microbatch, bool include_masks, std::optional<std::span<const TrainingDonorDescriptor>> planned_donors) {
 auto& p = *impl_;
 if (p.prepared_schedule || p.preparation.valid()) throw std::logic_error("training already has a prepared draw");
 if (!schedule || !slice.count || lane_index >= p.lanes.size() || !p.pool) throw std::logic_error("training lookahead requires a nonempty destination lane");
 p.preparation_stop = std::stop_source{};
 p.prepared_lane = lane_index;
 p.prepared_schedule = std::move(schedule);
 p.prepared_history = planned_donors ? nullptr : &history;
 p.prepared_epoch = epoch;
 p.prepared_rank = rank;
 p.prepared_microbatch = microbatch;
 const auto notify_failure = [](const PreparationObserver& observer, std::exception_ptr failure) noexcept {
  if (!observer) return;
  try {
   observer(nullptr, 0, std::move(failure));
  } catch (...) {}
 };
 // All preparation failures, including admission to the worker, are retained
 // until this draw is admitted. No peer failure callback runs in this job.
 try {
  p.preparation = p.pool->enqueue([&p, &history, lane_index, slice, seed, epoch, rank, microbatch, include_masks, planned_donors, completed = preparation_completed_, notify_failure] {
   auto& lane = p.lanes[lane_index];
   bool observer_called = false;
   try {
    std::lock_guard scratch(lane.input);
    if (p.preparation_stop.stop_requested()) return;
    if (lane.input.prepared) throw std::logic_error("training input already has a prepared draw");
    ScopedRuntimeContext worker_scope(p.runtime, lane_index + 1);
    torch_cuda::TorchCudaDeviceGuard device_guard(lane.stream.device_index());
    torch_cuda::TorchCudaStreamGuard stream_guard(lane.stream);
    p.prepared_batch = p.loader->describe_batch(*p.prepared_schedule, microbatch, p.global_batch, slice.begin, slice.count);
    std::stop_callback cancel(p.prepared_batch.stop, [&] { p.preparation_stop.request_stop(); });
    p.prepared_batch.stop = p.preparation_stop.get_token();
    lane.input.donors.clear();
    if (p.augmentation.enabled && p.augmentation.copy_paste_probability > 0) {
     const auto donors = planned_donors ? *planned_donors : history.prepare_draw(*p.loader, *p.prepared_schedule, slice, microbatch, p.augmentation);
     lane.input.donors.assign(donors.begin(), donors.end());
    }
    if (p.preparation_stop.stop_requested()) return;
    prepare_training_input(lane, *p.loader, p.prepared_batch, seed, epoch, rank, microbatch, include_masks);
    observer_called = true;
    if (completed) completed(&*lane.input.prepared, lane.input.targets.copy_stream_handle(), {});
   } catch (...) {
    if (!observer_called) notify_failure(completed, std::current_exception());
    throw;
   }
  });
 } catch (...) {
  // Retaining an enqueue failure must not allocate another promise while the
  // current optimizer attempt is still waiting for numerical completion.
  p.preparation_failure = std::current_exception();
  notify_failure(preparation_completed_, p.preparation_failure);
 }
}
void TrainingLanes::await_preparation() {
 auto& p = *impl_;
 if (!p.prepared_schedule) throw std::logic_error("training has no prepared draw to admit");
 if (p.preparation_failure) std::rethrow_exception(p.preparation_failure);
 if (!p.preparation.valid()) throw std::logic_error("prepared training draw was already admitted");
 try {
  p.preparation.get();
 } catch (...) {
  p.preparation_failure = std::current_exception();
  throw;
 }
}
void TrainingLanes::require_prepared_batch(const mmltk::backend::data::Batch& batch, std::size_t lane_index, int epoch, int rank, std::uint64_t microbatch) const {
 const auto& p = *impl_;
 if (lane_index != p.prepared_lane || epoch != p.prepared_epoch || rank != p.prepared_rank || microbatch != p.prepared_microbatch)
  throw std::logic_error("prepared training draw differs from admission");
 if (!p.prepared_schedule || p.preparation.valid() || p.preparation_failure || !p.lanes[p.prepared_lane].input.prepared) throw std::logic_error("training preparation has not completed successfully");
 const auto& expected = p.prepared_batch;
 if (!batch.owner || !batch.has_images() || batch.source != expected.source || batch.num_images != expected.num_images || batch.microbatch_key != expected.microbatch_key ||
     !std::ranges::equal(batch.draw_keys, expected.draw_keys) || !std::ranges::equal(std::span{batch.image_indices, batch.num_images}, std::span{expected.image_indices, expected.num_images}))
  throw std::logic_error("acquired training batch differs from its prepared draw");
}
bool TrainingLanes::has_prepared() const noexcept { return impl_->prepared_schedule != nullptr; }
void TrainingLanes::discard_prepared() {
 auto& p = *impl_;
 if (p.preparation.valid()) {
  p.preparation_stop.request_stop();
  // Discarded work never entered the logical trajectory. Join it without
  // promoting an unadmitted batch error to a previous successful update.
  try {
   p.preparation.get();
  } catch (...) {}
 }
 if (p.prepared_history) p.prepared_history->discard();
 p.preparation_failure = {};
 p.prepared_history = nullptr;
 p.prepared_batch = {};
 p.prepared_schedule.reset();
 for (auto& lane : p.lanes) {
  if (!lane.input.prepared) continue;
  torch_cuda::TorchCudaDeviceGuard device_guard(lane.stream.device_index());
  const auto copy_stream = torch_cuda::external_torch_cuda_stream(lane.input.targets.copy_stream_handle(), lane.stream.device_index());
  torch_cuda::TorchCudaStreamGuard stream_guard(copy_stream);
  TargetConsumerLease consumer(lane.input.targets, *lane.input.prepared, lane.stream.device_index());
  consumer.retire();
  lane.input.prepared.reset();
 }
}
std::future<TrainLaneResult> TrainingLanes::enqueue(DatasetBatchLease checkout, const mmltk::backend::ml::cuda::CudaEventPool::Lease* params_ready, std::size_t admitted_microbatches,
 double gradient_scale, size_t parameter_version, const DetectionConfig& detection_config, int device_id, std::uint64_t seed, int epoch, int rank, std::uint64_t augmentation_sequence,
 bool amp_enabled, at::ScalarType autocast_dtype, TrainingSupervisionRoute route, std::shared_ptr<TrainingTargetCounts> normalizer, TrainingGradientReducer& reducer, std::size_t lane_index,
 std::span<const TrainingDonorDescriptor> donors, bool synchronized_normalization) {
 auto& lane = impl_->lanes.at(lane_index);
 auto& loader = *impl_->loader;
 const auto& admitted_batch = checkout.batch(loader);
 if (impl_->prepared_schedule) require_prepared_batch(admitted_batch, lane_index, epoch, rank, augmentation_sequence);
 std::unique_lock reservation(lane.input);
 if (!lane.input.prepared) lane.input.donors.assign(donors.begin(), donors.end());
 auto& lane_pool = *impl_->pool;
 auto submitted = lane_pool.enqueue([this, failure = impl_->failure, runtime = impl_->runtime, &loader, &lane, submitted_checkout = std::move(checkout), params_ready, admitted_microbatches,
                                     gradient_scale, parameter_version, &detection_config, device_id, seed, epoch, rank, augmentation_sequence, amp_enabled, autocast_dtype, route,
                                     normalizer = std::move(normalizer), &reducer, lane_index, synchronized_normalization, reservation = std::move(reservation)]() mutable {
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
   if (!lane.input.prepared) prepare_training_input(lane, loader, batch, seed, epoch, rank, augmentation_sequence, detection_config.include_masks);
   auto prepared = std::move(*lane.input.prepared);
   lane.input.prepared.reset();
   TargetConsumerLease target_consumer(lane.input.targets, prepared, device_id);
   torch::Tensor normalized;
   {
    mmltk::common::logging::ScopedProfile profile_augment{"rfdetr.train.parallel.augment"};
    mmltk::common::logging::ScopedProfile profile_augmentation{"benchmark.rfdetr.train.augmentation"};
    normalized = lane.input.augmenter->run_prepared(batch, &loader, lane.input.donors);
   }
   const auto target_count = prepared_target_count(prepared);
   if (before_count_publication_) before_count_publication_(lane_index);
   normalizer->publish(lane_index, target_count);
   lease.AdoptOrderedConsumer(reinterpret_cast<std::uintptr_t>(lane.input.augmenter->prepare_batch_consumer()));
   static_cast<void>(lane.input.augmenter->finish_batch(batch));
   lease.Release();
   if (!lane.model) { throw std::runtime_error("parallel RF-DETR train lane is missing its model replica"); }
   if (lane.synced_parameter_version != parameter_version) {
    if (params_ready) { params_ready->wait(reinterpret_cast<std::uintptr_t>(lane.stream.stream()), "wait for parallel train parameter readiness"); }
    torch::NoGradGuard no_grad;
    if (!lane.copy_sources.empty()) at::_foreach_copy_(lane.copy_destinations, lane.copy_sources);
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
    SupervisionTimingLease step_timing(lane_owner, route_is_active(route), SupervisionTimingLease::Kind::Step);
    const TrainingStep step(admitted_microbatches, gradient_scale, amp_enabled, autocast_dtype);
    step.forward([&] {
     // A synchronized layer must follow its global target count. On the
     // ordinary path the count still overlaps the entire forward pass.
     std::optional<DeviceLossNormalizer> global_count;
     if (synchronized_normalization) global_count.emplace(normalizer->consume(lane_index, lane.stream.stream()));
     ModelOutputs outputs;
     if (route_uses_denoising(route)) {
      mmltk::common::logging::ScopedProfile profile_rfdetr_train_parallel_targets_handoff{"rfdetr.train.parallel.targets_handoff"};
      target_consumer.handoff();
      outputs = (*lane.model)
                 .forward_with_denoising(
                  NestedTensor{normalized, prepared.nested_mask}, prepared, TrainingStepIdentity{seed, static_cast<std::uint64_t>(epoch), static_cast<std::uint32_t>(rank), augmentation_sequence});
     } else {
      mmltk::common::logging::ScopedProfile profile_rfdetr_train_parallel_forward{"rfdetr.train.parallel.forward"};
      outputs = route_uses_match_free(route) ? (*lane.model).forward_for_match_free(NestedTensor{normalized, prepared.nested_mask})
                                             : (*lane.model).forward(NestedTensor{normalized, prepared.nested_mask}, true);
     }
     if (!route_uses_denoising(route)) {
      mmltk::common::logging::ScopedProfile profile_rfdetr_train_parallel_targets_handoff{"rfdetr.train.parallel.targets_handoff"};
      target_consumer.handoff();
     }
     if (!global_count) global_count.emplace(normalizer->consume(lane_index, lane.stream.stream()));
     const auto* observation = impl_->observation;
     const bool trace = observation && observation->update_trace_limit && !observation->update_trace_directory.empty() && parameter_version <= observation->update_trace_limit;
     std::vector<MaskLossObservation> masks;
     SupervisionTimingLease criterion_timing(lane_owner, route_is_active(route), SupervisionTimingLease::Kind::Criterion);
     loss_result = compute_routed_training_loss(*lane.model, route, outputs, prepared, *global_count, detection_config, trace ? &masks : nullptr);
     criterion_timing.finish();
     // Include the forward immediately following the last traced update.
     // Disabled observation neither visits nor transfers tensors.
     if (trace) {
      const auto name = "lane-" + std::to_string(seed) + "-" + std::to_string(rank) + "-" + std::to_string(epoch) + "-" + std::to_string(augmentation_sequence) + ".pt";
      write_lane_trace(std::filesystem::path(observation->update_trace_directory) / name, normalized, prepared, outputs, loss_result.ordinary_terms, masks);
     }
    });
    {
     mmltk::common::logging::ScopedProfile profile_rfdetr_train_parallel_grad{"rfdetr.train.parallel.grad"};
     reducer.arm(lane_index);
     // Hooks retain each produced tensor until its bucket accumulation has been
     // enqueued. The returned autograd inventory is never transported to main.
     static_cast<void>(step.gradients(loss_result.total, lane.grad_params));
     reducer.collect(lane_index);
     runtime->matcher_workspace().complete_assignments(lane.stream.stream());
    }
    target_consumer.retire();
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
    } catch (...) {}
   }
   normalizer->fail(std::current_exception());
   reducer.abort(std::current_exception());
   throw;
  }
 });
 if (impl_->prepared_schedule) {
  impl_->prepared_batch = {};
  impl_->prepared_schedule.reset();
  impl_->prepared_history = nullptr;
 }
 return submitted;
}
void TrainingLanes::settle(TrainLaneResult& result, int device_id) {
 wait_for_lane_result(result, device_id);
 record_lane_result_on_current_stream(result, device_id);
}
std::vector<std::vector<torch::Tensor>> TrainingLanes::gradient_leaves() const {
 std::vector<std::vector<torch::Tensor>> leaves;
 leaves.reserve(impl_->lanes.size());
 for (const auto& lane : impl_->lanes) leaves.push_back(lane.grad_params);
 return leaves;
}
void TrainingLanes::harvest_timing() {
 for (auto& lane : impl_->lanes) static_cast<void>(lane.model->harvest_supervision_timing());
}
void TrainingLanes::settle_targets() {
 discard_prepared();
 for (auto& lane : impl_->lanes) lane.input.targets.wait_for_pending_copy();
}
}  // namespace mmltk::backend::models::rfdetr
