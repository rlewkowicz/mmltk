#include "backend/data/compiled/compiled_format.h"
#include "backend/data/loading/compiled_source_reader.h"
#include "backend/data/loading/data_loading_options.h"
#include "backend/data/mask_run.h"
#include "common/math/checked_arithmetic.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "frameworks/gpu/image/device_context.h"
#include <cstddef>
#include <cuda_runtime_api.h>
#include <memory>
#include <utility>
#include "backend/data/loading/compiled_slice.h"
#include "backend/models/rfdetr/augmentation/gpu_augment_cuda.h"
#include "backend/ml/cuda/torch_cuda_utils.h"
#include "backend/ml/cuda/numa_host_tensor.h"
#include <algorithm>
#include <cstring>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include "backend/data/loading/dataset_loader.h"
#include "backend/models/rfdetr/contract/augmentation_config.h"
#include "backend/models/rfdetr/augmentation/gpu_augment.h"
#include "backend/models/rfdetr/augmentation/augmentation_plan.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include <torch/types.h>
#include "detail/gpu_augment_private.h"
#include "detail/training_data_plan.h"
#include "detail/target_builder_private.h"
import mmltk.common.logging.mmltk_logging;
import mmltk.common.logging.profile_utils;

namespace mmltk::backend::models::rfdetr {
/// Checks the retained CUDA device index before using Torch device guards and streams.
using mmltk::backend::ml::cuda::checked_device_index;
/// Obtains the current Torch stream for augmentation execution and consumer ordering.
using mmltk::backend::ml::cuda::current_torch_cuda_stream_object;
/// Restores the prior Torch device after scoped augmentation operations.
using mmltk::backend::ml::cuda::TorchCudaDeviceGuard;
/// Reports CUDA cache allocation, transfer and synchronization failures with operation context.
using mmltk::frameworks::gpu::ensure_cuda_ok;

namespace {
/// Throws a runtime error with the supplied message when an augmentation precondition fails.
void require(const bool condition, const std::string_view message) {
  if (!condition) {
    throw std::runtime_error(std::string(message));
  }
}

/// Computes the logical tensor payload in bytes or zero for undefined storage.
[[nodiscard]] std::size_t tensor_bytes(const torch::Tensor& tensor) noexcept {
  return tensor.defined() ? static_cast<std::size_t>(tensor.numel()) * tensor.element_size() : 0U;
}
}  // namespace

GpuBatchAugmenter::GpuBatchAugmenter(const GpuAugmentationConfig& config,
                                     const std::int64_t batch_capacity, const int height,
                                     const int width, mmltk::frameworks::gpu::DeviceContext context)
    : config_(config),
      resources_(std::make_shared<Resources>(std::move(context))),
      batch_capacity_(batch_capacity),
      height_(height),
      width_(width),
      device_id_(resources_->context.device()) {
  require(gpu_augmentation_config_valid(config_), "invalid GPU augmentation configuration");
  require(batch_capacity_ > 0 && height_ > 0 && width_ > 0,
          "invalid GPU augmentation tensor shape");
  TorchCudaDeviceGuard device_guard(checked_device_index(device_id_));
  const auto float_options = torch::TensorOptions()
                                 .dtype(torch::kFloat32)
                                 .device(mmltk::backend::ml::cuda::cuda_device(device_id_));
  resources_->output_ = torch::empty({batch_capacity_, 3, height_, width_}, float_options);
  batch_plan_.images.resize(static_cast<std::size_t>(batch_capacity_));
  donor_support_.resize(static_cast<std::size_t>(batch_capacity_));
  donor_joints_.resize(static_cast<std::size_t>(batch_capacity_));
  donor_metadata_.resize(static_cast<std::size_t>(batch_capacity_));
  planned_donor_metadata_.resize(static_cast<std::size_t>(batch_capacity_));
  materialized_donors_.resize(static_cast<std::size_t>(batch_capacity_));
  planned_sources_.resize(static_cast<std::size_t>(batch_capacity_));
  planned_keys_.reserve(static_cast<std::size_t>(batch_capacity_));
  planned_donors_.reserve(static_cast<std::size_t>(batch_capacity_));
  executor_ =
      std::make_unique<GpuAugmentationExecutor>(config_, static_cast<std::size_t>(batch_capacity_),
                                                height_, width_, resources_->context, retirement_);
  if (executor_->copy_paste_enabled()) {
    ensure_copy_paste_resources();
  }
}

void GpuBatchAugmenter::RequireActive() const {
  require(resources_ && executor_ && retirement_.admission_open(),
          "GPU augmentation has terminal custody");
}

void GpuBatchAugmenter::Retire(const cudaError_t status) noexcept {
  if (resources_)
    std::move(resources_retirement_)
        .Install(mmltk::frameworks::gpu::TerminalCudaCustody::Share(std::move(resources_)), status);
  // Shared admission is now closed. The executor retains its pending source,
  // output and prepared allocations through its own reserved terminal lease.
  executor_.reset();
}

void GpuBatchAugmenter::CheckSettlement(const cudaError_t status, const char* detail) {
  if (status == cudaSuccess)
    return;
  Retire(status);
  ensure_cuda_ok(status, detail);
}

void GpuBatchAugmenter::SettleUpload(const char* label) {
  if (!cache_upload_pending_)
    return;
  CheckSettlement(event_wait_(resources_->cache_upload_complete_), label);
  cache_upload_pending_ = false;
}

cudaError_t GpuBatchAugmenter::SettleCache() noexcept {
  const auto status =
      resources_->cache_stream_ ? stream_wait_(resources_->cache_stream_) : cudaSuccess;
  if (status == cudaSuccess) {
    cache_ready_pending_ = false;
    cache_upload_pending_ = false;
  }
  return status;
}

void GpuBatchAugmenter::ensure_copy_paste_resources() {
  if (resources_->donor_boxes_gpu_.defined()) {
    return;
  }
  // CLEANUP-IGNORE: Constructor output and lazy donor storage need separate CUDA guard lifetimes and allocation failure handling.
  TorchCudaDeviceGuard device_guard(checked_device_index(device_id_));
  const auto float_options = torch::TensorOptions()
                                 .dtype(torch::kFloat32)
                                 .device(mmltk::backend::ml::cuda::cuda_device(device_id_));
  const auto int64_options = torch::TensorOptions()
                                 .dtype(torch::kInt64)
                                 .device(mmltk::backend::ml::cuda::cuda_device(device_id_));
  try {
    resources_->donor_boxes_cpu_ =
        mmltk::backend::ml::cuda::numa_empty({batch_capacity_, 4}, torch::kFloat32, device_id_);
    resources_->donor_boxes_gpu_ = torch::empty({batch_capacity_, 4}, float_options);
    resources_->replacement_indices_cpu_ =
        mmltk::backend::ml::cuda::numa_empty({batch_capacity_}, torch::kInt64, device_id_);
    resources_->replacement_indices_gpu_ = torch::empty({batch_capacity_}, int64_options);
    mask_words_ = common::math::checked_cast<unsigned>(packed_mask_words_for_shape(height_, width_),
                                                       "donor mask extent overflow");
    resources_->donor_masks_ = torch::empty({batch_capacity_, mask_words_}, int64_options);
    resources_->donor_masks_cpu_ = mmltk::backend::ml::cuda::numa_empty(
        {batch_capacity_, mask_words_}, torch::kInt64, device_id_);
    int least_priority = 0;
    int greatest_priority = 0;
    ensure_cuda_ok(cudaDeviceGetStreamPriorityRange(&least_priority, &greatest_priority),
                   "cudaDeviceGetStreamPriorityRange for donor cache");
    (void)greatest_priority;
    ensure_cuda_ok(cudaStreamCreateWithPriority(&resources_->cache_stream_, cudaStreamNonBlocking,
                                                least_priority),
                   "cudaStreamCreateWithPriority for donor cache");
    ensure_cuda_ok(
        cudaEventCreateWithFlags(&resources_->image_read_complete_, cudaEventDisableTiming),
        "cudaEventCreateWithFlags for augmentation image read");
    ensure_cuda_ok(cudaEventCreateWithFlags(&resources_->cache_ready_, cudaEventDisableTiming),
                   "cudaEventCreateWithFlags for donor cache readiness");
    ensure_cuda_ok(
        cudaEventCreateWithFlags(&resources_->cache_upload_complete_, cudaEventDisableTiming),
        "cudaEventCreateWithFlags for donor upload staging");
    mmltk::common::logging::trace([&](auto& logger) {
      const std::size_t pinned_host_bytes = tensor_bytes(resources_->donor_boxes_cpu_) +
                                            tensor_bytes(resources_->replacement_indices_cpu_) +
                                            tensor_bytes(resources_->donor_masks_cpu_);
      const std::size_t device_bytes = tensor_bytes(resources_->donor_images_) +
                                       tensor_bytes(resources_->donor_masks_) +
                                       tensor_bytes(resources_->donor_boxes_gpu_) +
                                       tensor_bytes(resources_->replacement_indices_gpu_);
      logger.trace(
          "event=augment.copy_paste_resources_allocated device={} batch_capacity={} height={} "
          "width={} "
          "mask_words={} pinned_host_bytes={} device_bytes={}",
          device_id_, batch_capacity_, height_, width_, mask_words_, pinned_host_bytes,
          device_bytes);
    });
  } catch (...) {
    const auto released = release_copy_paste_resources();
    if (released != cudaSuccess)
      Retire(released);
    else
      resources_->donor_images_ = torch::Tensor{};
    throw;
  }
}

void GpuBatchAugmenter::reconfigure(const GpuAugmentationConfig& config) {
  RequireActive();
  require(!batch_run_pending_,
          "GPU augmentation cannot be reconfigured before the current batch is finished");
  TorchCudaDeviceGuard device_guard(checked_device_index(device_id_));
  CheckSettlement(SettleCache(), "cudaStreamSynchronize before augmentation reconfigure");
  plan_prepared_ = false;
  executor_->Reconfigure(config);
  config_ = config;
  if (executor_->copy_paste_enabled()) {
    ensure_copy_paste_resources();
  }
}

GpuBatchAugmenter::~GpuBatchAugmenter() {
  executor_.reset();
  // Failed execution retains this exact tensor/stream aggregate in terminal custody.
  if (resources_.use_count() != 1)
    return;
  int previous_device = -1;
  const bool restore_device = cudaGetDevice(&previous_device) == cudaSuccess &&
                              previous_device != device_id_ &&
                              cudaSetDevice(device_id_) == cudaSuccess;
  const auto released = release_copy_paste_resources();
  if (released != cudaSuccess)
    Retire(released);
  if (restore_device) {
    (void)cudaSetDevice(previous_device);
  }
}

cudaError_t GpuBatchAugmenter::release_copy_paste_resources() noexcept {
  if (const auto status = SettleCache(); status != cudaSuccess)
    return status;
  for (auto* event : {&resources_->cache_upload_complete_, &resources_->image_read_complete_,
                      &resources_->cache_ready_}) {
    if (*event == nullptr)
      continue;
    const auto released = cudaEventDestroy(*event);
    if (released != cudaSuccess)
      return released;
    *event = nullptr;
  }
  if (resources_->cache_stream_ != nullptr) {
    const auto released = cudaStreamDestroy(resources_->cache_stream_);
    if (released != cudaSuccess)
      return released;
    resources_->cache_stream_ = nullptr;
  }
  return cudaSuccess;
}

void GpuBatchAugmenter::materialize_donors(const mmltk::backend::data::DatasetLoader& source,
                                           std::span<const TrainingDonorDescriptor> descriptors) {
  require(descriptors.size() <= static_cast<std::size_t>(batch_capacity_),
          "logical donor batch exceeds physical capacity");
  bool needs_upload = false;
  for (std::size_t slot = 0; slot < descriptors.size(); ++slot)
    needs_upload |= batch_plan_.images[slot].paste_donor_slot >= 0 &&
                    descriptors[slot] != materialized_donors_[slot];
  if (!needs_upload)
    return;
  const auto stream = resources_->cache_stream_;
  SettleUpload("settle logical donor staging");
  // Previous augmentation has finished reading originals before their replacement.
  // Only this transfer stream waits; host planning and lane work remain independent.
  if (current_batch_size_ > 0)
    CheckSettlement(cudaStreamWaitEvent(stream, resources_->image_read_complete_, 0),
                    "wait for logical donor readers");
  try {
    for (std::size_t slot = 0; slot < descriptors.size(); ++slot) {
      const auto& descriptor = descriptors[slot];
      if (batch_plan_.images[slot].paste_donor_slot < 0 || descriptor == materialized_donors_[slot])
        continue;
      donor_metadata_[slot] = planned_donor_metadata_[slot];
      const auto& selected = planned_sources_[slot];
      const auto support = selected.support;
      donor_support_[slot].assign(support.begin(), support.end());
      donor_joints_[slot].assign(selected.joints.begin(), selected.joints.end());
      if (descriptor.valid) {
        auto& reader = source.reader();
        if (reader.actual() == data::SourceTransfer::DmaRequired) {
          reader.annotations(
              descriptor.image_index, {}, false, stream, [&](const data::AnnotationSlices& inputs) {
                ensure_cuda_ok(
                    prepare_compiled_donor(
                        inputs.source, descriptor.annotation_index, width_, height_,
                        resources_->donor_masks_.data_ptr<std::int64_t>() + slot * mask_words_,
                        mask_words_, resources_->donor_boxes_gpu_.data_ptr<float>() + slot * 4,
                        stream),
                    "project compiled donor support");
              });
        } else if (donor_metadata_[slot].has_mask) {
          auto* mask = resources_->donor_masks_cpu_.data_ptr<std::int64_t>() + slot * mask_words_;
          pack_compiled_rle_pairs(support, {mask, static_cast<std::size_t>(mask_words_)});
          ensure_cuda_ok(
              copy_(resources_->donor_masks_.data_ptr<std::int64_t>() + slot * mask_words_, mask,
                    mask_words_ * sizeof(std::int64_t), cudaMemcpyHostToDevice, stream),
              "upload logical donor support");
        } else {
          auto* box = resources_->donor_boxes_cpu_.data_ptr<float>() + slot * 4;
          std::copy(donor_metadata_[slot].box.begin(), donor_metadata_[slot].box.end(), box);
          ensure_cuda_ok(copy_(resources_->donor_boxes_gpu_.data_ptr<float>() + slot * 4, box,
                               4 * sizeof(float), cudaMemcpyHostToDevice, stream),
                         "upload logical donor box");
        }
      }
      materialized_donors_[slot] = descriptor;
    }
    ensure_cuda_ok(cudaEventRecord(resources_->cache_upload_complete_, stream),
                   "record logical donor staging custody");
    cache_upload_pending_ = true;
    ensure_cuda_ok(cudaEventRecord(resources_->cache_ready_, stream),
                   "record selected donor readiness");
    cache_ready_pending_ = true;
  } catch (...) {
    CheckSettlement(SettleCache(), "settle failed logical donor publication");
    std::fill(materialized_donors_.begin(), materialized_donors_.end(), TrainingDonorDescriptor{});
    for (auto& donor : donor_metadata_)
      donor.label = -1;
    throw;
  }
}

GpuAugmentationBatchView GpuBatchAugmenter::batch_view(
    const mmltk::backend::data::Batch& batch) const {
  return {
    .input = batch.device_images,
    .output = resources_->output_.data_ptr<float>(),
    .image_indices = {batch.image_indices, batch.num_images},
    .height = height_,
    .width = width_,
    .output_domain = GpuAugmentationOutputDomain::ModelNormalized,
    .input_custody = batch.image_custody.lock(),
    .output_custody = resources_,
    .input_capacity_bytes = batch.image_capacity_bytes,
    .output_capacity_bytes = tensor_bytes(resources_->output_),
    .ranges = batch.ranges,
    .stop = batch.stop,
  };
}

torch::Tensor GpuBatchAugmenter::run(const mmltk::backend::data::Batch& batch,
                                     const std::uint64_t seed, const int epoch, const int rank,
                                     const std::uint64_t sequence,
                                     const mmltk::backend::data::DatasetLoader* source,
                                     std::span<const TrainingDonorDescriptor> supplied_donors) {
  prepare(batch, seed, epoch, rank, sequence, source, supplied_donors);
  return run_prepared(batch, source, supplied_donors);
}

void GpuBatchAugmenter::prepare(const mmltk::backend::data::Batch& batch, const std::uint64_t seed,
                                const int epoch, const int rank, const std::uint64_t sequence,
                                const mmltk::backend::data::DatasetLoader* source,
                                std::span<const TrainingDonorDescriptor> supplied_donors) {
  RequireActive();
  require(static_cast<std::int64_t>(batch.num_images) <= batch_capacity_,
          "GPU augmentation batch exceeds preallocated capacity");
  require(!batch_run_pending_,
          "GPU augmentation planning requires the previous batch to be finished");
  plan_prepared_ = false;
  require(batch.num_images == 0U || batch.image_indices != nullptr,
          "GPU augmentation requires image identities");
  const auto device_index = checked_device_index(device_id_);
  TorchCudaDeviceGuard device_guard(device_index);
  // A same-device Torch guard can leave a fresh lane thread unbound. Donor
  // staging must run in the retained context before its first pinned allocation.
  resources_->context.Bind();
  logical_donors_ = source != nullptr;
  if (source && executor_->copy_paste_enabled()) {
    require(supplied_donors.size() == batch.num_images,
            "logical donors must align with the local image batch");
    require(source->image_width() == static_cast<std::uint32_t>(width_) &&
                source->image_height() == static_cast<std::uint32_t>(height_),
            "logical donor source geometry differs");
    for (std::size_t slot = 0; slot < supplied_donors.size(); ++slot) {
      auto selected = resolve_training_donor(*source, supplied_donors[slot]);
      planned_donor_metadata_[slot] = selected.metadata;
      planned_sources_[slot] = std::move(selected);
    }
  }
  current_epoch_ = epoch;
  current_rank_ = rank;
  current_sequence_ = sequence;
  cache_consumer_prepared_ = false;
  mmltk::common::logging::ScopedProfile profile_rfdetr_augment_plan{"rfdetr.augment.plan"};
  const auto selection = logical_donors_ ? GpuAugmentationDonorSelection::Aligned
                                         : GpuAugmentationDonorSelection::Cached;
  const auto metadata = logical_donors_ ? std::span{planned_donor_metadata_}.first(batch.num_images)
                                        : std::span{donor_metadata_};
  const auto raw_batch = batch_view(batch);
  batch_plan_ =
      batch.draw_keys.empty()
          ? executor_->PrepareTraining(raw_batch, seed, epoch, rank, sequence, metadata, selection,
                                       next_staging_slot_)
          : executor_->Prepare(raw_batch, batch.draw_keys, metadata, selection, next_staging_slot_);
  for (auto& image : batch_plan_.images) {
    if (image.paste_donor_slot < 0)
      continue;
    const auto slot = static_cast<std::size_t>(image.paste_donor_slot);
    if (logical_donors_)
      planned_sources_[slot].bind(image);
    else
      TrainingDonorAnnotations{.support = donor_support_[slot], .joints = donor_joints_[slot]}.bind(
          image);
  }
  planned_keys_.assign(batch.draw_keys.begin(), batch.draw_keys.end());
  planned_donors_.assign(supplied_donors.begin(), supplied_donors.end());
  planned_source_ = source;
  planned_microbatch_key_ = batch.microbatch_key;
  plan_prepared_ = true;
}

torch::Tensor GpuBatchAugmenter::run_prepared(
    const mmltk::backend::data::Batch& batch, const mmltk::backend::data::DatasetLoader* source,
    std::span<const TrainingDonorDescriptor> supplied_donors) {
  RequireActive();
  require(plan_prepared_, "GPU augmentation execution requires a prepared batch");
  require(source == planned_source_ && std::ranges::equal(supplied_donors, planned_donors_),
          "prepared GPU augmentation donors differ");
  require(batch.num_images == batch_plan_.active_size,
          "prepared GPU augmentation batch shape differs");
  require(batch.microbatch_key == planned_microbatch_key_ &&
              std::ranges::equal(batch.draw_keys, planned_keys_),
          "prepared GPU augmentation draw keys differ");
  require(batch.num_images == 0U || (batch.has_images() && batch.image_indices != nullptr),
          "GPU augmentation requires loader device images and identities");
  plan_prepared_ = false;
  const auto device_index = checked_device_index(device_id_);
  TorchCudaDeviceGuard device_guard(device_index);
  resources_->context.Bind();
  const cudaStream_t stream = current_torch_cuda_stream_object(device_index).stream();
  const auto raw_batch = batch_view(batch);
  if (!source && executor_->copy_paste_enabled() && !resources_->donor_images_.defined())
    resources_->donor_images_ = torch::empty_like(resources_->output_);
  const GpuAugmentationDonorBatchView donors{
    .images = !source && executor_->copy_paste_enabled()
                  ? resources_->donor_images_.data_ptr<float>()
                  : nullptr,
    .masks = executor_->copy_paste_enabled() && resources_->donor_masks_.defined()
                 ? resources_->donor_masks_.data_ptr<std::int64_t>()
                 : nullptr,
    .boxes =
        executor_->copy_paste_enabled() ? resources_->donor_boxes_gpu_.data_ptr<float>() : nullptr,
    .mask_words = mask_words_,
    .selection = logical_donors_ ? GpuAugmentationDonorSelection::Aligned
                                 : GpuAugmentationDonorSelection::Cached,
    .image_custody = resources_,
    .image_capacity_bytes =
        source ? tensor_bytes(resources_->output_) : tensor_bytes(resources_->donor_images_),
    .ranges = source ? &source->reader() : nullptr,
  };
  if (source && executor_->copy_paste_enabled())
    materialize_donors(*source, supplied_donors);
  if (cache_ready_pending_) {
    CheckSettlement(cudaStreamWaitEvent(stream, resources_->cache_ready_, 0),
                    "cudaStreamWaitEvent for donor cache readiness");
    cache_ready_pending_ = false;
  }
  executor_->RunPrepared(raw_batch, donors, stream);
  next_staging_slot_ = (next_staging_slot_ + 1U) % 2U;
  current_batch_size_ = static_cast<std::int64_t>(batch.num_images);
#if MMLTK_ENABLE_PROFILING
  std::int64_t paste_count = 0;
  std::int64_t resized_count = 0;
  for (std::size_t image = 0U; image < batch.num_images; ++image) {
    paste_count += batch_plan_.images[image].paste_donor_slot >= 0 ? 1 : 0;
    resized_count += batch_plan_.images[image].resize_scale != 1.0F ? 1 : 0;
  }
  mmltk::common::logging::profile_add_value("rfdetr.augment.resize_selected", resized_count);
  mmltk::common::logging::profile_add_value("rfdetr.augment.copy_paste_selected", paste_count);
#endif
  if (executor_->copy_paste_enabled()) {
    CheckSettlement(cudaEventRecord(resources_->image_read_complete_, stream),
                    "cudaEventRecord for augmentation image read");
  }
  batch_run_pending_ = true;
  return current_batch_size_ == batch_capacity_
             ? resources_->output_
             : resources_->output_.narrow(0, 0, current_batch_size_);
}

cudaStream_t GpuBatchAugmenter::prepare_batch_consumer() {
  RequireActive();
  const auto device_index = checked_device_index(device_id_);
  require(batch_run_pending_,
          "GPU augmentation cache consumer preparation requires a completed run submission");
  if (!executor_->copy_paste_enabled() || current_batch_size_ == 0) {
    return current_torch_cuda_stream_object(device_index).stream();
  }
  require(resources_->cache_stream_ != nullptr && resources_->image_read_complete_ != nullptr,
          "copy-paste cache consumer resources are not initialized");
  TorchCudaDeviceGuard device_guard(device_index);
  CheckSettlement(
      cudaStreamWaitEvent(resources_->cache_stream_, resources_->image_read_complete_, 0),
      "cudaStreamWaitEvent for donor image consumption");
  cache_consumer_prepared_ = true;
  return resources_->cache_stream_;
}

cudaStream_t GpuBatchAugmenter::finish_batch(const mmltk::backend::data::Batch& batch) {
  RequireActive();
  mmltk::common::logging::ScopedProfile profile_rfdetr_augment_cache_submit{
    "rfdetr.augment.cache_submit"};
  require(batch_run_pending_, "GPU augmentation cache publication requires an active batch");
  const auto device_index = checked_device_index(device_id_);
  const cudaStream_t current_stream = current_torch_cuda_stream_object(device_index).stream();
  const auto trace_batch_plan = [&] {
    mmltk::common::logging::trace([&](auto& logger) {
      std::int64_t valid_slots = 0;
      for (const auto& donor : donor_metadata_) {
        valid_slots += donor.label >= 0 ? 1 : 0;
      }
      logger.trace(
          "event=gpu_augment_launch device={} epoch={} rank={} sequence={} batch={} height={} "
          "width={} "
          "enabled={} remap={} valid_donor_slots={} copy_paste_probability={}",
          device_id_, current_epoch_, current_rank_, current_sequence_, current_batch_size_,
          height_, width_, config_.enabled, executor_->remaps_pixels(), valid_slots,
          config_.copy_paste_probability);
      for (std::int64_t image = 0; image < current_batch_size_; ++image) {
        const auto& plan = batch_plan_.images[static_cast<std::size_t>(image)];
        logger.trace(
            "event=gpu_augment_image device={} epoch={} rank={} sequence={} image={} "
            "resize_scale={} "
            "resize_offset_x={} resize_offset_y={} paste_donor_slot={} paste_label={} "
            "paste_box=[{},{},{},{}] cache_source_ordinal={} cache_source_label={} paste_masked={} "
            "paste_support_runs={}",
            device_id_, current_epoch_, current_rank_, current_sequence_, image, plan.resize_scale,
            plan.resize_offset_x, plan.resize_offset_y, plan.paste_donor_slot, plan.paste_label,
            plan.paste_output_box[0], plan.paste_output_box[1], plan.paste_output_box[2],
            plan.paste_output_box[3], plan.cache_source_ordinal, plan.cache_source.label,
            plan.paste_masked, plan.paste_support_count);
      }
    });
  };
  if (logical_donors_ || !executor_->copy_paste_enabled() || current_batch_size_ == 0) {
    batch_run_pending_ = false;
    trace_batch_plan();
    return current_stream;
  }
  require(resources_->cache_stream_ != nullptr, "copy-paste cache resources are not initialized");
  require(cache_consumer_prepared_, "copy-paste cache consumer was not prepared");
  TorchCudaDeviceGuard device_guard(checked_device_index(device_id_));
  try {
    // Reuse pinned upload storage only after its preceding DMA reads complete.
    // Image/cache consumers remain ordered on the owning streams below.
    SettleUpload("cudaEventSynchronize for donor upload staging reuse");
    require(batch.num_images == static_cast<std::size_t>(current_batch_size_) &&
                batch.device_images != nullptr,
            "donor cache publication requires the active source batch");
    // Prepare host allocations before publishing replacement metadata or submitting cache updates.
    for (std::int64_t image = 0; image < current_batch_size_; ++image) {
      const auto& plan = batch_plan_.images[static_cast<std::size_t>(image)];
      if (plan.cache_source_ordinal < 0)
        continue;
      require(batch.image_indices != nullptr &&
                  (batch.source != nullptr || batch.annotation_views != nullptr),
              "donor cache replacement requires source labels and identities");
      const auto entry = batch.annotations(image);
      require(static_cast<std::size_t>(plan.cache_source_ordinal) < entry.labels.size(),
              "donor cache source ordinal exceeds source labels");
      const auto& instance = entry.labels[plan.cache_source_ordinal];
      require(!instance.is_crowd(), "crowd annotation cannot enter the donor cache");
      (void)entry.instance_rle(instance);
      donor_support_[static_cast<std::size_t>(image)].reserve(instance.mask_rle_pairs);
      donor_joints_[static_cast<std::size_t>(image)].reserve(
          entry.instance_joints(plan.cache_source_ordinal).size());
    }
    auto* replacements = resources_->replacement_indices_cpu_.data_ptr<std::int64_t>();
    auto* packed_support = resources_->donor_masks_cpu_.data_ptr<std::int64_t>();
#if MMLTK_ENABLE_PROFILING
    std::int64_t replacement_count = 0;
#endif
    for (std::int64_t image = 0; image < batch_capacity_; ++image) {
      replacements[image] = -1;
    }
    for (std::int64_t image = 0; image < current_batch_size_; ++image) {
      auto& plan = batch_plan_.images[static_cast<std::size_t>(image)];
      replacements[image] = plan.cache_source_ordinal;
      if (plan.cache_source_ordinal >= 0) {
#if MMLTK_ENABLE_PROFILING
        ++replacement_count;
#endif
        const auto entry = batch.annotations(image);
        const auto& instance = entry.labels[plan.cache_source_ordinal];
        auto& support = donor_support_[static_cast<std::size_t>(image)];
        support.clear();
        const auto joints = entry.instance_joints(plan.cache_source_ordinal);
        donor_joints_[static_cast<std::size_t>(image)].assign(joints.begin(), joints.end());
        if (instance.mask_rle_pairs != 0) {
          const auto runs = entry.instance_rle(instance);
          support.assign(runs.begin(), runs.end());
        }
        pack_compiled_rle_pairs(
            support, {packed_support + image * mask_words_, static_cast<std::size_t>(mask_words_)});
        materialized_donors_[static_cast<std::size_t>(image)] = {};
        auto& metadata = donor_metadata_[static_cast<std::size_t>(image)];
        metadata = plan.cache_source;
        metadata.has_mask = instance.has_mask();
        metadata.sampling_identity = GpuAugmentationDonor::identity(
            metadata.dataset_index, static_cast<std::uint32_t>(plan.cache_source_ordinal));
      }
    }
    float* donor_boxes = resources_->donor_boxes_cpu_.data_ptr<float>();
    for (std::int64_t slot = 0; slot < batch_capacity_; ++slot) {
      std::copy(donor_metadata_[static_cast<std::size_t>(slot)].box.begin(),
                donor_metadata_[static_cast<std::size_t>(slot)].box.end(), donor_boxes + slot * 4);
    }
    const std::size_t map_bytes =
        static_cast<std::size_t>(current_batch_size_) * sizeof(std::int64_t);
    ensure_cuda_ok(
        copy_(resources_->replacement_indices_gpu_.data_ptr<std::int64_t>(), replacements,
              map_bytes, cudaMemcpyHostToDevice, resources_->cache_stream_),
        "cudaMemcpyAsync for donor replacements");
    for (std::int64_t first = 0; first < current_batch_size_;) {
      if (replacements[first] < 0) {
        ++first;
        continue;
      }
      auto end = first + 1;
      while (end < current_batch_size_ && replacements[end] >= 0)
        ++end;
      const auto words = static_cast<std::size_t>((end - first) * mask_words_);
      ensure_cuda_ok(copy_(resources_->donor_masks_.data_ptr<std::int64_t>() + first * mask_words_,
                           packed_support + first * mask_words_, words * sizeof(std::int64_t),
                           cudaMemcpyHostToDevice, resources_->cache_stream_),
                     "cudaMemcpyAsync for original donor support");
      first = end;
    }
    ensure_cuda_ok(copy_(resources_->donor_boxes_gpu_.data_ptr<float>(), donor_boxes,
                         static_cast<std::size_t>(batch_capacity_) * 4 * sizeof(float),
                         cudaMemcpyHostToDevice, resources_->cache_stream_),
                   "cudaMemcpyAsync for donor boxes");
    ensure_cuda_ok(cudaEventRecord(resources_->cache_upload_complete_, resources_->cache_stream_),
                   "cudaEventRecord for donor upload staging");
    cache_upload_pending_ = true;
    update_gpu_augmentation_donor_cache(
        batch.device_images, resources_->donor_images_.data_ptr<float>(),
        resources_->replacement_indices_gpu_.data_ptr<std::int64_t>(), current_batch_size_,
        static_cast<std::int64_t>(height_) * width_, resources_->cache_stream_);
    ensure_cuda_ok(cudaEventRecord(resources_->cache_ready_, resources_->cache_stream_),
                   "cudaEventRecord for donor cache readiness");
    cache_ready_pending_ = true;
#if MMLTK_ENABLE_PROFILING
    mmltk::common::logging::profile_add_value("rfdetr.augment.cache_replacements",
                                              replacement_count);
    mmltk::common::logging::profile_add_value(
        "rfdetr.augment.cache_image_bytes",
        replacement_count * 3 * static_cast<std::int64_t>(height_) * width_ * sizeof(float));
    mmltk::common::logging::profile_add_value(
        "rfdetr.augment.cache_mask_bytes",
        replacement_count * mask_words_ * static_cast<std::int64_t>(sizeof(std::int64_t)));
#endif
  } catch (...) {
    // A failed publication cannot leave host metadata selecting partially
    // uploaded image/support pairs. Drain submitted reads before returning.
    if (!resources_)
      throw;
    const auto settled = SettleCache();
    if (settled != cudaSuccess) {
      Retire(settled);
      throw;
    }
    for (auto& metadata : donor_metadata_)
      metadata.label = -1;
    batch_run_pending_ = false;
    cache_consumer_prepared_ = false;
    throw;
  }
  batch_run_pending_ = false;
  cache_consumer_prepared_ = false;
  trace_batch_plan();
  return resources_->cache_stream_;
}
}  // namespace mmltk::backend::models::rfdetr
