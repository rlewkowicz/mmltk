#include "backend/models/rfdetr/core/evaluation.h"
#include "backend/ml/cuda/numa_host_tensor.h"
#include <ATen/Context.h>
#include <c10/cuda/CUDAGuard.h>
#include <c10/cuda/CUDAStream.h>
#include <cuda_runtime.h>
#include <torch/torch.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <exception>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
#include "backend/models/rfdetr/core/detection_types.h"
#include "backend/models/rfdetr/core/keypoint_layout.h"
#include "backend/models/rfdetr/core/detection/detail/mask_pack_cuda.h"
#include "backend/models/rfdetr/core/postprocess.h"
#include "backend/data/loading/dataset_loader.h"
#include "evaluation_runtime.h"
#include "common/concurrency/worker_pool.h"
#include "common/math/checked_arithmetic.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include "frameworks/gpu/cuda/cuda_device_scope.h"
#include <torch/types.h>
#include "backend/ml/cuda/torch_cuda_utils.h"
import mmltk.common.logging.mmltk_logging;
import mmltk.common.logging.profile_utils;

/// Collects CUDA operations and Torch guard types used by prediction readback and profiling.
namespace mmltk::backend::models::rfdetr::evaluator_detail {
/// Scopes CUDA device changes while allocating readback slots.
using CudaGuard = ::c10::cuda::CUDAGuard;
/// Scopes Torch work to an external prediction stream.
using CudaStreamGuard = ::c10::cuda::CUDAStreamGuard;
/// Represents a checked CUDA device ordinal in Torch calls.
using DeviceIndex = ::c10::DeviceIndex;
/// Carries CUDA status through nonthrowing readback settlement.
using ::cudaError_t;
/// Identifies CUDA events retained by timing and staging owners.
using ::cudaEvent_t;
/// Allocates timing-capable CUDA events for measured phases.
using ::cudaEventCreate;
/// Allocates readiness events with explicit timing policy.
using ::cudaEventCreateWithFlags;
/// Releases event handles on their owning device.
using ::cudaEventDestroy;
/// Measures milliseconds between two recorded CUDA events.
using ::cudaEventElapsedTime;
/// Enqueues an event marker on the supplied CUDA stream.
using ::cudaEventRecord;
/// Waits on the host for recorded device work to complete.
using ::cudaEventSynchronize;
/// Reads the selected CUDA device before cleanup switches devices.
using ::cudaGetDevice;
/// Selects the owning CUDA device for event release.
using ::cudaSetDevice;
/// Identifies the CUDA queue producing staged data.
using ::cudaStream_t;
/// Indicates a successful CUDA runtime operation.
using ::cudaSuccess;
/// Wraps an existing CUDA stream as a Torch stream on the specified device.
using ::c10::cuda::getStreamFromExternal;
/// Validates that a device ordinal fits the Torch index type.
using ::mmltk::backend::ml::cuda::checked_device_index;
/// Event creation flag used for readiness fences without elapsed-time measurement.
inline constexpr unsigned int kCudaEventDisableTiming = cudaEventDisableTiming;
}  // namespace mmltk::backend::models::rfdetr::evaluator_detail

namespace mmltk::backend::models::rfdetr {
/// Validates device ordinals before binding Torch guards to evaluation work.
using evaluator_detail::checked_device_index;
/// Represents creation or synchronization failures returned by evaluation events.
using evaluator_detail::cudaError_t;
/// Holds the event handles associated with a timed batch.
using evaluator_detail::cudaEvent_t;
/// Creates one timing marker per validation phase endpoint.
using evaluator_detail::cudaEventCreate;
/// Creates a prediction readiness marker without timing overhead.
using evaluator_detail::cudaEventCreateWithFlags;
/// Destroys allocated markers during timing rollback or buffer teardown.
using evaluator_detail::cudaEventDestroy;
/// Obtains CUDA phase duration before conversion to profile seconds.
using evaluator_detail::cudaEventElapsedTime;
/// Records validation boundaries or final copy readiness on an ordered stream.
using evaluator_detail::cudaEventRecord;
/// Waits for the last measured postprocessing event before accumulating durations.
using evaluator_detail::cudaEventSynchronize;
/// Saves the previous device when destroying a prediction slot event.
using evaluator_detail::cudaGetDevice;
/// Keeps slot allocation and copy operations on the selected Torch device.
using evaluator_detail::CudaGuard;
/// Switches to the event owner and restores the previous device during cleanup.
using evaluator_detail::cudaSetDevice;
/// Types stream handles received from the evaluation lanes.
using evaluator_detail::cudaStream_t;
/// Directs tensor copies onto the checked readback stream for the guarded scope.
using evaluator_detail::CudaStreamGuard;
/// Distinguishes completed readbacks from failures requiring terminal retirement.
using evaluator_detail::cudaSuccess;
/// Holds the validated device index for prediction transfer guards.
using evaluator_detail::DeviceIndex;
/// Adapts the caller's raw readback queue for use by Torch operations.
using evaluator_detail::getStreamFromExternal;
/// Disables timing for reusable slot completion events.
using evaluator_detail::kCudaEventDisableTiming;
/// Raises an operation-specific error on failed CUDA evaluation calls.
using mmltk::frameworks::gpu::ensure_cuda_ok;

void capture_sdp_backend_flags(EvaluationProfileRecord& profile) {
  const auto& context = at::globalContext();
  profile.sdp_flash_enabled = context.userEnabledFlashSDP();
  profile.sdp_mem_efficient_enabled = context.userEnabledMemEfficientSDP();
  profile.sdp_math_enabled = context.userEnabledMathSDP();
  profile.sdp_cudnn_enabled = context.userEnabledCuDNNSDP();
}

const char* evaluation_precision_name(const at::ScalarType scalar_type) noexcept {
  switch (scalar_type) {
    case at::kFloat:
      return "fp32";
    case at::kHalf:
      return "fp16";
    case at::kBFloat16:
      return "bf16";
    default:
      return "other";
  }
}

EvaluationCudaBatchTiming::EvaluationCudaBatchTiming() {
  for (cudaEvent_t& event : events_) {
    const cudaError_t status = cudaEventCreate(&event);
    if (status != cudaSuccess) {
      destroy_events();
      ensure_cuda_ok(status, "cudaEventCreate for validation profile timing");
    }
  }
}

EvaluationCudaBatchTiming::~EvaluationCudaBatchTiming() {
  destroy_events();
}

void EvaluationCudaBatchTiming::record_start(const Phase phase, cudaStream_t stream) {
  ensure_cuda_ok(cudaEventRecord(events_[event_index(phase, false)], stream),
                 "cudaEventRecord for validation profile phase start");
}

void EvaluationCudaBatchTiming::record_stop(const Phase phase, cudaStream_t stream) {
  ensure_cuda_ok(cudaEventRecord(events_[event_index(phase, true)], stream),
                 "cudaEventRecord for validation profile phase stop");
}

void EvaluationCudaBatchTiming::accumulate(EvaluationProfileRecord& profile) const {
  ensure_cuda_ok(cudaEventSynchronize(events_[event_index(Phase::Postprocess, true)]),
                 "cudaEventSynchronize for validation profile timing");
  profile.preprocessing_seconds += elapsed_seconds(Phase::Preprocessing);
  profile.model_forward_seconds += elapsed_seconds(Phase::ModelForward);
  profile.postprocess_seconds += elapsed_seconds(Phase::Postprocess);
}

double EvaluationCudaBatchTiming::elapsed_seconds(const Phase phase) const {
  float elapsed_milliseconds = 0.0F;
  ensure_cuda_ok(cudaEventElapsedTime(&elapsed_milliseconds, events_[event_index(phase, false)],
                                      events_[event_index(phase, true)]),
                 "cudaEventElapsedTime for validation profile phase");
  return static_cast<double>(elapsed_milliseconds) / 1000.0;
}

void EvaluationCudaBatchTiming::destroy_events() noexcept {
  for (cudaEvent_t& event : events_) {
    if (event != nullptr) {
      cudaEventDestroy(event);
      event = nullptr;
    }
  }
}

EvaluationCudaTimingPool::EvaluationCudaTimingPool(const size_t slot_count) {
  if (slot_count == 0) {
    throw std::invalid_argument("validation CUDA timing pool requires at least one slot");
  }
  slots_.reserve(slot_count);
  free_slots_.reserve(slot_count);
  for (size_t slot_index = 0; slot_index < slot_count; ++slot_index) {
    slots_.push_back(std::make_unique<EvaluationCudaBatchTiming>());
    free_slots_.push_back(slot_count - slot_index - 1U);
  }
}

EvaluationCudaTimingLease EvaluationCudaTimingPool::acquire() {
  if (free_slots_.empty()) {
    throw std::logic_error("validation CUDA timing pool exhausted");
  }
  const size_t slot_index = free_slots_.back();
  free_slots_.pop_back();
  return EvaluationCudaTimingLease{slots_[slot_index].get(), slot_index};
}

void EvaluationCudaTimingPool::release(EvaluationCudaTimingLease& lease) {
  if (!lease || lease.slot_index >= slots_.size() ||
      slots_[lease.slot_index].get() != lease.timing) {
    throw std::logic_error("invalid validation CUDA timing lease release");
  }
  free_slots_.push_back(lease.slot_index);
  lease = {};
}

PredictionBufferSlotPool::PredictionBufferSlotPool(const size_t slot_count,
                                                   const PredictionBufferConfig& config) {
  if (slot_count == 0) {
    throw std::runtime_error("prediction buffer slot pool requires at least one slot");
  }
  if (config.batch_capacity <= 0 || config.prediction_capacity <= 0 || config.device_id < 0) {
    throw std::invalid_argument(
        "prediction buffer configuration requires positive batch and prediction capacity");
  }
  if (config.mask_shape && (config.mask_shape->first == 0 || config.mask_shape->second == 0)) {
    throw std::invalid_argument(
        "prediction mask buffer configuration requires positive dimensions");
  }
  CudaGuard device_guard(checked_device_index(config.device_id));
  if (!config.settlement.event || !config.settlement.stream)
    throw std::invalid_argument("missing validation readback settlement operation");
  slots_.reserve(slot_count);
  free_slots_.reserve(slot_count);
  const auto& mask_shape = config.mask_shape;
  for (size_t slot_index = 0; slot_index < slot_count; ++slot_index) {
    auto slot = std::make_shared<PinnedPredictionBuffers>();
    slot->settlement = config.settlement;
    slot->allow_mask_reconfiguration = config.allow_mask_reconfiguration;
    slot->bbox.ensure_capacity(config.batch_capacity, config.prediction_capacity);
    if (mask_shape) {
      PinnedMaskPredictionBuffers& mask_buffers = slot->mask.emplace();
      mask_buffers.ensure_capacity(config.batch_capacity, config.prediction_capacity,
                                   config.batch_capacity, config.prediction_capacity,
                                   mask_shape->first, mask_shape->second, config.device_id);
    }
    slot->ensure_ready_event(config.device_id);
    slots_.push_back(std::move(slot));
    free_slots_.push_back(slot_count - slot_index - 1U);
  }
}

PredictionBufferLease PredictionBufferSlotPool::acquire() {
  std::unique_lock<std::mutex> lock(mutex_);
  cv_.wait(lock, [this] { return !free_slots_.empty() || !retirement_.owner.admission_open(); });
  if (!retirement_.owner.admission_open())
    ensure_cuda_ok(retirement_.owner.fact().first_failure, "validation readback pool is retired");
  const size_t slot_index = free_slots_.back();
  free_slots_.pop_back();
  lock.unlock();
  PredictionBufferLease lease;
  lease.buffers = slots_.at(slot_index);
  lease.buffers->transition(PredictionSlotState::Free, PredictionSlotState::GpuFilling,
                            "prediction slot acquisition");
  lease.release_guard = std::shared_ptr<void>(
      nullptr, [pool = shared_from_this(), slot_index](void*) { pool->release(slot_index); });
  return lease;
}

void PinnedPredictionBuffers::settle_copy(cudaStream_t partial_stream) noexcept {
  if (settlement_failure != cudaSuccess)
    return;
  mmltk::frameworks::gpu::CudaDeviceScope scope(mmltk::frameworks::gpu::CudaDeviceOwner{
    event_device_id, this, [](void* context, cudaError_t status) noexcept {
      static_cast<PinnedPredictionBuffers*>(context)->settlement_failure = status;
    }});
  const auto status =
      scope ? (partial_stream ? settlement.stream(partial_stream) : settlement.event(ready_event))
            : scope.status();
  settlement_failure = scope.FinalizeStatus(status);
}

cudaError_t PinnedPredictionBuffers::wait_for_readback() noexcept {
  if (settlement_failure != cudaSuccess)
    return settlement_failure;
  if (state.load(std::memory_order_acquire) == PredictionSlotState::D2HPending) {
    settle_copy(nullptr);
    if (settlement_failure == cudaSuccess) {
      pending_gpu = {};
      state.store(PredictionSlotState::CpuMatching, std::memory_order_release);
    }
  }
  return settlement_failure;
}

void PredictionBufferSlotPool::release(size_t slot_index) noexcept {
  auto& slot = *slots_[slot_index];
  // The last borrow may retire an unconsumed batch during cancellation.
  const auto status = slot.wait_for_readback();
  {
    std::lock_guard lock(mutex_);
    if (status != cudaSuccess) {
      if (retirement_.lease)
        std::move(retirement_.lease)
            .Install(mmltk::frameworks::gpu::TerminalCudaCustody::Share(shared_from_this()),
                     status);
    } else {
      slot.pending_gpu = {};
      slot.state.store(PredictionSlotState::Free, std::memory_order_release);
      free_slots_.push_back(slot_index);
    }
  }
  if (status == cudaSuccess)
    cv_.notify_one();
  else
    cv_.notify_all();
}

PinnedPredictionBuffers::~PinnedPredictionBuffers() {
  if (ready_event != nullptr) {
    int previous_device_id = -1;
    const bool restore_device =
        event_device_id >= 0 && cudaGetDevice(&previous_device_id) == cudaSuccess &&
        previous_device_id != event_device_id && cudaSetDevice(event_device_id) == cudaSuccess;
    cudaEventDestroy(ready_event);
    if (restore_device) {
      cudaSetDevice(previous_device_id);
    }
    ready_event = nullptr;
  }
}

void PinnedBBoxPredictionBuffers::ensure_capacity(int64_t batch_count, int64_t prediction_count) {
  if (batch_capacity >= batch_count && prediction_capacity >= prediction_count &&
      scores_cpu.defined() && labels_cpu.defined() && boxes_cpu.defined()) {
    return;
  }
  batch_capacity = std::max<int64_t>(batch_capacity, batch_count);
  prediction_capacity = std::max<int64_t>(prediction_capacity, prediction_count);
  scores_cpu =
      mmltk::backend::ml::cuda::numa_empty({batch_capacity, prediction_capacity}, torch::kFloat32);
  labels_cpu =
      mmltk::backend::ml::cuda::numa_empty({batch_capacity, prediction_capacity}, torch::kInt64);
  boxes_cpu = mmltk::backend::ml::cuda::numa_empty({batch_capacity, prediction_capacity, 4},
                                                   torch::kFloat32);
  counts_cpu = mmltk::backend::ml::cuda::numa_empty({batch_capacity}, torch::kInt64);
}

void PinnedMaskPredictionBuffers::ensure_capacity(const int64_t batch_count,
                                                  const int64_t prediction_count,
                                                  const int64_t batch_capacity,
                                                  const int64_t prediction_capacity,
                                                  const uint32_t height, const uint32_t width,
                                                  const int device_id) {
  const int64_t required_bytes =
      (mmltk::common::math::checked_cast<int64_t>(height, "prediction mask height overflow") *
           mmltk::common::math::checked_cast<int64_t>(width, "prediction mask width overflow") +
       7) /
      8;
  if (masks_cpu.defined() && masks_cpu.dim() == 3 && masks_cpu.size(0) >= batch_count &&
      masks_cpu.size(1) >= prediction_count && masks_gpu.defined() &&
      masks_gpu.device().is_cuda() && masks_gpu.get_device() == device_id &&
      mask_height == height && mask_width == width && packed_mask_bytes == required_bytes) {
    return;
  }
  mask_height = height;
  mask_width = width;
  packed_mask_bytes = required_bytes;
  const std::vector<int64_t> packed_shape{batch_capacity, prediction_capacity, packed_mask_bytes};
  masks_cpu = mmltk::backend::ml::cuda::numa_empty(packed_shape, torch::kUInt8, device_id);
  masks_gpu = torch::empty(
      packed_shape, torch::TensorOptions().dtype(torch::kUInt8).device(torch::kCUDA, device_id));
}

void PinnedPredictionBuffers::ensure_ready_event(int device_id) {
  if (ready_event != nullptr && event_device_id == device_id) {
    return;
  }
  if (ready_event != nullptr) {
    CudaGuard previous_device_guard(checked_device_index(event_device_id));
    ensure_cuda_ok(cudaEventDestroy(ready_event), "cudaEventDestroy for prediction staging slot");
    ready_event = nullptr;
  }
  CudaGuard device_guard(checked_device_index(device_id));
  ensure_cuda_ok(cudaEventCreateWithFlags(&ready_event, kCudaEventDisableTiming),
                 "cudaEventCreateWithFlags for prediction staging slot");
  event_device_id = device_id;
}

torch::Tensor PinnedPredictionBuffers::stage_keypoint_xy(const torch::Tensor& source,
                                                         std::int64_t batch_count,
                                                         std::int64_t prediction_count) {
  if (!source.defined() || source.dim() != 4 || source.size(0) < batch_count ||
      source.size(1) != prediction_count ||
      std::cmp_greater(source.size(2), mmltk::backend::data::catalog::kKeypointsPerClassCapacity) ||
      source.size(3) != KeypointPredictionPacket::size || !source.is_cuda() ||
      source.get_device() != event_device_id || !source.is_floating_point())
    throw std::invalid_argument("invalid keypoint staging extent");
  static_cast<void>(checked_prediction_extent(source.numel(), source.element_size(),
                                              kMaximumPredictionTensorBytes));
  constexpr auto x = KeypointPredictionPacket::index<^^KeypointPrediction::x>();
  static_assert(KeypointPredictionPacket::index<^^KeypointPrediction::y>() == x + 1);
  const auto xy =
      source.narrow(0, 0, batch_count).narrow(-1, x, KeypointPredictionView::joint_stride);
  const auto count = xy.numel();
  if (!keypoint_xy_gpu.defined() || keypoint_xy_gpu.numel() < count) {
    auto gpu = torch::empty({count}, source.options().dtype(torch::kFloat32));
    keypoint_xy_cpu =
        mmltk::backend::ml::cuda::numa_empty({count}, torch::kFloat32, event_device_id);
    keypoint_xy_gpu = std::move(gpu);
  }
  const auto packed = keypoint_xy_gpu.narrow(0, 0, count).view(xy.sizes());
  auto host = keypoint_xy_cpu.narrow(0, 0, count).view(xy.sizes());
  packed.copy_(xy);
  host.copy_(packed, true);
  return host;
}

void PinnedPredictionBuffers::transition(const PredictionSlotState expected,
                                         const PredictionSlotState next, const char* operation) {
  PredictionSlotState observed = expected;
  if (!state.compare_exchange_strong(observed, next, std::memory_order_acq_rel,
                                     std::memory_order_acquire)) {
    throw std::logic_error(std::string(operation) +
                           " encountered an invalid prediction slot state");
  }
}

namespace {
/// Visits corresponding host and device scores, labels, boxes and available counts for transfer or
/// accounting.
void visit_bbox_transfers(const StagedBBoxPredictionBatch& host, const PostprocessedBatch& device,
                          const auto& transfer) {
  transfer(host.scores_cpu, device.scores);
  transfer(host.labels_cpu, device.labels);
  transfer(host.boxes_cpu, device.boxes);
  if (device.counts.defined())
    transfer(host.counts_cpu, device.counts);
}
}  // namespace

// NOLINTBEGIN(clang-analyzer-cplusplus.NewDeleteLeaks)
StagedPredictionBatch stage_prediction_batch(
    PostprocessedBatch predictions, size_t category_count, size_t max_dets_per_image,
    PredictionBufferLease lease, int device_id, void* stream_handle,
    std::shared_ptr<const mmltk::backend::data::catalog::ClassCatalog> catalog) {
  mmltk::common::logging::ScopedProfile profile_rfdetr_native_eval_stage_prediction_batch{
    "rfdetr.native.eval.stage_prediction_batch"};
  if (!lease.buffers) {
    throw std::runtime_error("stage_prediction_batch requires a valid prediction buffer lease");
  }
  auto& buffers = *lease.buffers;
  buffers.pending_gpu = std::move(predictions);
  const auto& batch = buffers.pending_gpu;
  if (!batch.scores.defined() || batch.scores.dim() != 2 || !batch.labels.defined() ||
      batch.labels.dim() != 2 || !batch.boxes.defined() || batch.boxes.dim() != 3 ||
      batch.boxes.size(2) != 4) {
    throw std::runtime_error(
        "staged prediction tensors must be scores[B,K], labels[B,K], and boxes[B,K,4]");
  }
  const auto images = std::span{lease.buffers->images};
  const int64_t batch_count =
      mmltk::common::math::checked_cast<int64_t>(images.size(), "prediction batch size overflow");
  const int64_t prediction_count = batch.scores.size(1);
  if (batch_count <= 0 || batch.size() < batch_count || batch.labels.size(0) < batch_count ||
      batch.labels.size(1) != prediction_count || batch.boxes.size(0) < batch_count ||
      batch.boxes.size(1) != prediction_count) {
    throw std::runtime_error("prediction metadata and staged tensor shapes are not aligned");
  }
  if (buffers.bbox.batch_capacity < batch_count ||
      buffers.bbox.prediction_capacity < prediction_count || !buffers.bbox.scores_cpu.defined() ||
      !buffers.bbox.labels_cpu.defined() || !buffers.bbox.boxes_cpu.defined()) {
    throw std::runtime_error("prediction batch exceeds the configured bbox staging capacity");
  }
  if (buffers.ready_event == nullptr || buffers.event_device_id != device_id) {
    throw std::runtime_error("prediction batch device does not match the configured staging slot");
  }
  const auto prefix = [&](const auto& tensor) {
    return tensor.narrow(0, 0, batch_count).narrow(1, 0, prediction_count);
  };
  StagedBBoxPredictionBatch bbox{prefix(buffers.bbox.scores_cpu), prefix(buffers.bbox.labels_cpu),
                                 prefix(buffers.bbox.boxes_cpu),
                                 buffers.bbox.counts_cpu.narrow(0, 0, batch_count)};
  const auto& [score_view, label_view, box_view, count_view] = bbox;
  if (score_view.stride(1) != 1 || label_view.stride(1) != 1 || box_view.stride(1) != 4 ||
      box_view.stride(2) != 1) {
    throw std::logic_error("pinned prediction bbox buffers have unexpected strides");
  }
  auto stream = reinterpret_cast<cudaStream_t>(stream_handle);
  if (stream == nullptr) {
    throw std::runtime_error("stage_prediction_batch requires a CUDA stream");
  }
  std::optional<StagedMaskPredictionBatch> staged_mask;
  std::optional<torch::Tensor> staged_keypoints;
  try {
    const DeviceIndex checked_index = checked_device_index(device_id);
    CudaGuard device_guard(checked_index);
    CudaStreamGuard stream_guard(getStreamFromExternal(stream, checked_index));
    {
      mmltk::common::logging::ScopedProfile profile_rfdetr_native_eval_d2h_boxes_labels_scores{
        "rfdetr.native.eval.d2h_boxes_labels_scores"};
      visit_bbox_transfers(bbox, batch, [&](const auto& host, const auto& source) {
        host.copy_(source.narrow(0, 0, batch_count), true);
      });
      if (!batch.counts.defined())
        count_view.fill_(prediction_count);
    }
    if (batch.keypoints) {
      if (!catalog || catalog->size() != category_count)
        throw std::invalid_argument("keypoint staging requires an admitted class catalog");
      staged_keypoints = buffers.stage_keypoint_xy(*batch.keypoints, batch_count, prediction_count);
    }
    if (batch.masks.has_value()) {
      const torch::Tensor& source_masks = *batch.masks;
      if (source_masks.dim() != 4 || source_masks.size(0) < batch_count ||
          source_masks.size(1) != prediction_count) {
        throw std::runtime_error("predicted masks must be [batch,num_predictions,height,width]");
      }
      const uint32_t mask_height = mmltk::common::math::checked_cast<uint32_t>(
          source_masks.size(2), "prediction mask height overflow");
      const uint32_t mask_width = mmltk::common::math::checked_cast<uint32_t>(
          source_masks.size(3), "prediction mask width overflow");
      const bool mask_configuration_matches =
          buffers.mask && buffers.mask->masks_cpu.defined() && buffers.mask->masks_gpu.defined() &&
          buffers.mask->masks_gpu.device().is_cuda() &&
          buffers.mask->masks_gpu.get_device() == device_id &&
          buffers.mask->mask_height == mask_height && buffers.mask->mask_width == mask_width &&
          buffers.mask->masks_cpu.size(0) >= batch_count &&
          buffers.mask->masks_cpu.size(1) >= prediction_count;
      if (!mask_configuration_matches) {
        if (!buffers.allow_mask_reconfiguration) {
          throw std::runtime_error("prediction masks do not match the configured staging capacity");
        }
        if (!buffers.mask) {
          buffers.mask.emplace();
        }
        buffers.mask->ensure_capacity(batch_count, prediction_count, buffers.bbox.batch_capacity,
                                      buffers.bbox.prediction_capacity, mask_height, mask_width,
                                      device_id);
      }
      auto mask_view =
          buffers.mask->masks_cpu.narrow(0, 0, batch_count).narrow(1, 0, prediction_count);
      auto packed_gpu_view =
          buffers.mask->masks_gpu.narrow(0, 0, batch_count).narrow(1, 0, prediction_count);
      if (mask_view.stride(1) != buffers.mask->packed_mask_bytes || mask_view.stride(2) != 1 ||
          !packed_gpu_view.is_contiguous()) {
        throw std::logic_error("pinned prediction mask buffer has unexpected strides");
      }
      mmltk::common::logging::ScopedProfile profile_rfdetr_native_eval_d2h_masks{
        "rfdetr.native.eval.d2h_masks"};
      pack_bool_masks_cuda_into(source_masks.narrow(0, 0, batch_count), packed_gpu_view);
      mask_view.copy_(packed_gpu_view, true);
      staged_mask = StagedMaskPredictionBatch{std::move(mask_view), mask_height, mask_width};
    } else if (buffers.mask) {
      throw std::runtime_error(
          "prediction batch omitted masks required by the configured staging slot");
    }
    ensure_cuda_ok(cudaEventRecord(buffers.ready_event, stream),
                   "cudaEventRecord for prediction staging slot");
    buffers.transition(PredictionSlotState::GpuFilling, PredictionSlotState::D2HPending,
                       "prediction D2H submission");
  } catch (...) {
    buffers.settle_copy(stream);
    throw;
  }
  return StagedPredictionBatch{
    std::move(images),  std::move(bbox),  std::move(staged_mask),
    max_dets_per_image, std::move(lease), std::move(staged_keypoints),
  };
}

// NOLINTEND(clang-analyzer-cplusplus.NewDeleteLeaks)
namespace {
/// Adds monotonic elapsed nanoseconds to a selected atomic counter when profiling is active.
void record_profile_duration(EvaluationProfileRecord* profile,
                             std::atomic<std::uint64_t> EvaluationProfileRecord::* counter,
                             const std::chrono::steady_clock::time_point started) {
  if (profile == nullptr)
    return;
  const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now() - started);
  (profile->*counter)
      .fetch_add(static_cast<std::uint64_t>(elapsed.count()), std::memory_order_relaxed);
}

/// Serializes the first host readback wait and lets later readers reuse established readiness.
void synchronize_staged_prediction_batch(StagedPredictionBatch& staged,
                                         EvaluationProfileRecord* profile) {
  if (!staged.lease.buffers || staged.lease.buffers->ready_event == nullptr) {
    throw std::runtime_error("encoded prediction batch is missing its staging event");
  }
  PinnedPredictionBuffers& buffers = *staged.lease.buffers;
  std::lock_guard<std::mutex> consume_lock(buffers.consume_mutex);
  if (buffers.state.load(std::memory_order_acquire) == PredictionSlotState::CpuMatching) {
    return;
  }
  const auto started = profile != nullptr ? std::chrono::steady_clock::now()
                                          : std::chrono::steady_clock::time_point{};
  ensure_cuda_ok(buffers.wait_for_readback(), "cudaEventSynchronize for prediction staging slot");
  record_profile_duration(profile, &EvaluationProfileRecord::d2h_wait_nanoseconds, started);
}

/// Waits for staged data and rejects out-of-range image positions or counts beyond row capacity.
int64_t settled_prediction_count(StagedPredictionBatch& staged, std::size_t image_index,
                                 EvaluationProfileRecord* profile) {
  if (image_index >= staged.images.size()) {
    throw std::out_of_range("staged prediction image index exceeds the active image count");
  }
  synchronize_staged_prediction_batch(staged, profile);
  const auto count = staged.bbox.counts_cpu[image_index].item<int64_t>();
  if (count < 0 || count > staged.bbox.scores_cpu.size(1))
    throw std::runtime_error("invalid settled prediction count");
  return count;
}

/// Matches a settled image's boxes and optional masks or joints against compiled references and
/// records candidate statistics.
ImageEvaluationMatches match_staged_prediction_image(StagedPredictionBatch& staged,
                                                     std::size_t image_index,
                                                     EvaluationProfileRecord* profile,
                                                     const EvaluationDatasetOwner& dataset) {
  mmltk::common::logging::ScopedNvtxRange range{"encode_staged_prediction_image",
                                                mmltk::common::logging::nvtx_color_orange};
  mmltk::common::logging::ScopedProfile consume{"rfdetr.native.eval.consume_staged_image"};
  const auto count = settled_prediction_count(staged, image_index, profile);
  const auto image_offset = static_cast<int64_t>(image_index);
  const BBoxPredictionView bbox_view{
    static_cast<int>(staged.images[image_index].image_id),
    staged.bbox.scores_cpu.data_ptr<float>() + image_offset * staged.bbox.scores_cpu.stride(0),
    staged.bbox.labels_cpu.data_ptr<std::int64_t>() +
        image_offset * staged.bbox.labels_cpu.stride(0),
    staged.bbox.boxes_cpu.data_ptr<float>() + image_offset * staged.bbox.boxes_cpu.stride(0),
    static_cast<size_t>(count),
    staged.bbox.scores_cpu.stride(1),
    staged.bbox.labels_cpu.stride(1),
    staged.bbox.boxes_cpu.stride(1),
  };
  std::optional<PackedMaskPredictionView> mask_view;
  if (staged.mask) {
    mask_view = PackedMaskPredictionView{
      staged.mask->masks_cpu.data_ptr<std::uint8_t>() +
          image_offset * staged.mask->masks_cpu.stride(0),
      staged.mask->masks_cpu.stride(1),
      staged.mask->height,
      staged.mask->width,
    };
  }
  const auto match_started = profile != nullptr ? std::chrono::steady_clock::now()
                                                : std::chrono::steady_clock::time_point{};
  std::optional<KeypointPredictionView> keypoints;
  if (staged.keypoint_xy_cpu)
    keypoints = KeypointPredictionView{
      staged.keypoint_xy_cpu->data_ptr<float>() + image_offset * staged.keypoint_xy_cpu->stride(0),
      staged.keypoint_xy_cpu->stride(1), static_cast<size_t>(staged.keypoint_xy_cpu->size(2))};
  auto matches = dataset.match_predictions(staged.images[image_index].dataset_index, bbox_view,
                                           mask_view, staged.max_dets_per_image, {}, keypoints);
  if (profile != nullptr) {
    record_profile_duration(profile, &EvaluationProfileRecord::cpu_match_nanoseconds,
                            match_started);
    profile->iou_candidate_count.fetch_add(
        matches.bbox_iou_candidate_count + matches.mask_iou_candidate_count,
        std::memory_order_relaxed);
    profile->mask_iou_candidate_count.fetch_add(matches.mask_iou_candidate_count,
                                                std::memory_order_relaxed);
    if (mask_view)
      profile->mask_task_count.fetch_add(1U, std::memory_order_relaxed);
  }
  return matches;
}
}  // namespace

void enqueue_prediction_batch_matching(EvaluationMatchQueue& matches,
                                       mmltk::common::concurrency::WorkerPool& workers,
                                       StagedPredictionBatch&& staged,
                                       EvaluationProfileRecord* profile) {
  if (profile && staged.lease.buffers) {
    const auto mask_bytes = staged.mask ? staged.mask->masks_cpu.nbytes() : 0U;
    const auto coordinate_bytes = staged.keypoint_xy_cpu ? staged.keypoint_xy_cpu->nbytes() : 0U;
    visit_bbox_transfers(
        staged.bbox, staged.lease.buffers->pending_gpu,
        [&](const auto& host, const auto&) { profile->transferred_bytes += host.nbytes(); });
    profile->transferred_bytes += coordinate_bytes + mask_bytes;
    profile->mask_transferred_bytes += mask_bytes;
  }
  auto batch = std::make_shared<StagedPredictionBatch>(std::move(staged));
  matches.submit(workers, batch->images.size(),
                 [batch, profile](const EvaluationDatasetOwner& dataset, std::size_t image) {
                   return match_staged_prediction_image(*batch, image, profile, dataset);
                 });
}

void prepare_prediction_batch_metadata(std::vector<PredictionBatchMetadata>& metadata,
                                       const mmltk::backend::data::Batch& batch) {
  if (!batch.source || (batch.num_images && !batch.image_indices))
    throw std::invalid_argument("prediction batch lacks its compiled index");
  metadata.clear();
  metadata.reserve(batch.num_images);
  for (size_t image_index = 0; image_index < batch.num_images; ++image_index) {
    const auto dataset_index = batch.image_indices[image_index];
    constexpr auto invalid = "prediction dataset slot is not eligible";
    const auto image_id = evaluation_image_id(dataset_index, invalid);
    if (!batch.source->eligible(dataset_index))
      throw std::out_of_range(invalid);
    metadata.push_back(PredictionBatchMetadata{dataset_index, image_id});
  }
}

mmltk::backend::data::DatasetLoader::Config make_loader_config(
    const std::string& compiled_path, size_t batch_size, bool shuffle, int prefetch_factor,
    int gather_workers, const std::string& cpu_affinity, int device_id, uint64_t seed,
    uint32_t batch_shard_rank, uint32_t batch_shard_count) {
  mmltk::backend::data::DatasetLoader::Config config;
  config.compiled_path = std::filesystem::absolute(std::filesystem::path(compiled_path)).string();
  config.batch_size = batch_size;
  config.shuffle = shuffle;
  config.prefetch_factor = prefetch_factor;
  config.gather_workers = std::max(gather_workers, 1);
  config.cpu_affinity = cpu_affinity;
  config.device_id = device_id;
  config.seed = seed;
  config.batch_shard_rank = batch_shard_rank;
  config.batch_shard_count = batch_shard_count;
  config.drop_last = true;
  return config;
}
}  // namespace mmltk::backend::models::rfdetr
