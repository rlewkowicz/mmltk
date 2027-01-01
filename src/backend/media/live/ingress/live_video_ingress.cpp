#include "live_video_ingress.h"
#include "phone_capture.h"
#include "gpu/live_gpu_publication.h"
#include "backend/imaging/raster/image_operations.h"
#include <exception>
#include "timing/live_measurement.h"
#include "live_analysis_measurement.h"
#include "backend/media/capture/capture_types.h"
#include "common/math/checked_arithmetic.h"
#include "frameworks/gpu/cuda/cuda_priority.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include "frameworks/gpu/memory/device_dma_pool.h"
#include "frameworks/gpu/memory/dma_backing.h"
#include <cuda_runtime_api.h>
#include <linux/videodev2.h>
#include <atomic>
#include <algorithm>
#include <array>
#include <span>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <stdexcept>
#include <utility>
#include "common/system/time_utils.h"
#include <spdlog/spdlog.h>
import mmltk.common.logging.mmltk_logging;

namespace mmltk::backend::media::live {
/// Supplies the steady-clock timestamps used for ingress observations.
namespace system = mmltk::common::system;

namespace {
/// Trace a screen transfer stage and outcome against its frame identity.
void observe_screen_transfer(const LiveFrameId& frame, const char* stage,
                             const capture::Status& status) noexcept {
  common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
    log.trace(
        R"({{"event":"live.screen.transfer","session":{},"frame":{},"stage":"{}","code":{}}})",
        frame.session, frame.sequence, stage, static_cast<unsigned>(status.code));
  });
}

/// Limits simultaneous camera uploads through intermediate device storage to two.
constexpr std::uint32_t maximum_camera_staging = 2;

/// Bound transfer credits by requested depth and available host reads, applying the staging limit
/// to NV12.
std::uint32_t camera_credit_count(const capture::CaptureFormatInfo& format,
                                  std::uint32_t requested) noexcept {
  const auto available = std::min(requested, capture::maximum_host_reads(format.lease_slots));
  return format.pixel_format == V4L2_PIX_FMT_NV12 ? std::min(available, maximum_camera_staging)
                                                  : available;
}

/// Resolve V4L2 defaults for matrix and quantization, rejecting unsupported YCbCr encodings.
video::VideoColorConversion camera_color(const capture::CaptureFormatInfo& format) {
  video::VideoColorConversion conversion;
  const auto colorspace = format.colorspace
                              ? format.colorspace
                              : static_cast<std::uint32_t>(V4L2_MAP_COLORSPACE_DEFAULT(
                                    format.width <= 720 && format.height <= 576,
                                    format.width >= 1280 && format.height >= 720));
  const auto encoding = format.ycbcr_encoding
                            ? format.ycbcr_encoding
                            : static_cast<std::uint32_t>(V4L2_MAP_YCBCR_ENC_DEFAULT(colorspace));
  switch (encoding) {
    case V4L2_YCBCR_ENC_601:
    case V4L2_YCBCR_ENC_XV601:
    case V4L2_YCBCR_ENC_SYCC:
      conversion.set_matrix(video::VideoColorConversion::bt601);
      break;
    case V4L2_YCBCR_ENC_709:
    case V4L2_YCBCR_ENC_XV709:
      conversion.set_matrix(video::VideoColorConversion::bt709);
      break;
    case V4L2_YCBCR_ENC_BT2020:
      conversion.set_matrix(video::VideoColorConversion::bt2020);
      break;
    case V4L2_YCBCR_ENC_SMPTE240M:
      conversion.set_matrix(video::VideoColorConversion::smpte240m);
      break;
    default:
      throw std::runtime_error("unsupported camera YCbCr color matrix");
  }
  const auto quantization =
      format.quantization
          ? format.quantization
          : static_cast<std::uint32_t>(V4L2_MAP_QUANTIZATION_DEFAULT(false, colorspace, encoding));
  conversion.full_range = quantization == V4L2_QUANTIZATION_FULL_RANGE;
  return conversion;
}

/// Create a high-priority nonblocking stream and untimed event, leaving partial resources with
/// their retained owner.
void create_transfer_handles(LiveCudaCommandScope& scope,
                             LiveRetainedCudaStorage::Handles& handles) {
  if (scope.Allocation(gpu::cuda_stream_create_with_highest_priority(
          &handles.stream, cudaStreamNonBlocking)) != cudaSuccess)
    throw std::runtime_error("create Live ingress stream");
  if (scope.Allocation(cudaEventCreateWithFlags(&handles.event, cudaEventDisableTiming)) !=
      cudaSuccess)
    throw std::runtime_error("create Live ingress event");
}

/// Replace pitched device storage and report whether failure occurred during allocation or
/// installation.
void* allocate_pitched(LiveCudaCommandScope& scope, LiveRetainedCudaStorage::Handles& handles,
                       std::size_t& pitch, std::size_t row_bytes, std::size_t rows) {
  const auto prepared = handles.allocation.Replace(
      [&](void*& address) { return cudaMallocPitch(&address, &pitch, row_bytes, rows); }, cudaFree);
  if (scope.RecordReplacement(prepared) != cudaSuccess)
    throw std::runtime_error(prepared.allocation_failed() ? "allocate Live ingress pixels"
                                                          : "install Live ingress pixels");
  return handles.allocation.active();
}
}  // namespace

LiveVideoIngress::CameraTransfers::CameraTransfers(
    capture::CaptureSession& source, LivePhysicalCudaContext context, std::uint32_t ingress_depth,
    VisualExtent receiver, std::function<void()> wake, gpu::SourceChannels order)
    : format(source.snapshot_format()),
      camera(source),
      cuda(std::move(context)),
      depth(camera_credit_count(format, ingress_depth)),
      staging_depth(format.transport == capture::CaptureTransport::UsbVramDma ? 0
                    : format.pixel_format == V4L2_PIX_FMT_NV12 || format.width > receiver.width ||
                            format.height > receiver.height
                        ? std::min(depth, maximum_camera_staging)
                        : 0),
      credits(std::make_shared_for_overwrite<Credit[]>(depth)) {
  if (!depth || !format.width || !format.height)
    throw std::invalid_argument("Live camera transfer requires an admitted frame layout");
  signal->set_listener(std::move(wake));
  const bool nv12 = format.pixel_format == V4L2_PIX_FMT_NV12;
  if (nv12)
    color = camera_color(format);
  color.order = order;
  auto scope = cuda.scope();
  if (!scope)
    throw std::runtime_error("enter Live camera transfer CUDA scope");
  const auto rows = std::size_t{format.height} + (nv12 ? format.height / 2 : 0);
  for (auto& credit : std::span(credits.get(), staging_depth)) {
    credit.wake = signal;
    credit.upload = std::make_shared<LiveRetainedCudaStorage>(cuda.device(), cuda.release_status());
    auto& handles = credit.upload->handles();
    create_transfer_handles(scope, handles);
    allocate_pitched(scope, handles, credit.pitch, format.pixels().stride, rows);
  }
  common::logging::observe("live", spdlog::level::debug, [&](auto& log) {
    log.debug(
        R"({{"event":"live.camera.negotiated","width":{},"height":{},"pixel_format":{},"fps_numerator":{},"fps_denominator":{},"usb_path":"{}","usb_mbps":{}}})",
        format.width, format.height, format.pixel_format, format.cadence.negotiated.numerator,
        format.cadence.negotiated.denominator, format.link.usb_path,
        format.link.speed_mbps.value_or(0));
    std::size_t transfer_bytes = 0;
    for (const auto& credit : std::span(credits.get(), staging_depth))
      transfer_bytes += credit.pitch * rows;
    log.debug(
        R"({{"event":"live.camera.storage","device":{},"host_slots":{},"size_image":{},"registered_bytes":{},"transfer_depth":{},"staging_depth":{},"transfer_bytes":{}}})",
        cuda.device(), format.host_slots, format.size_image,
        std::uint64_t{format.host_slots} * format.registered_bytes_per_slot, depth, staging_depth,
        transfer_bytes);
  });
}

LiveVideoIngress::CameraTransfers::~CameraTransfers() {
  signal->set_listener({});
  // Notification callbacks can still be returning after the output stream
  // proved its read complete. Their detached routes share this physical pool.
  auto scope = cuda.scope();
  for (const auto& credit : std::span(credits.get(), staging_depth)) {
    const auto status = scope ? scope.Record(cudaStreamSynchronize(credit.upload->handles().stream))
                              : scope.status();
    if (status != cudaSuccess && unconfirmed == cudaSuccess)
      unconfirmed = status;
  }
  if (unconfirmed != cudaSuccess)
    std::move(retirement.lease)
        .Install(gpu::TerminalCudaCustody::Share(std::move(credits)), unconfirmed);
}

LiveVideoIngress::LiveVideoIngress(CameraTransfers* camera, VisualExtent capacity,
                                   const std::uint32_t count, LivePhysicalCudaContext cuda,
                                   ScreenFrameTransfer* screen_transfer,
                                   LivePerformanceTracker* performance)
    : capacity_(capacity),
      cuda_(std::move(cuda)),
      camera_(camera),
      performance_(performance),
      slots_(count ? std::make_shared_for_overwrite<DeviceSlot[]>(count) : nullptr),
      automatic_direct_(screen_transfer && screen_transfer->automatic_direct()),
      slot_count_(count) {
  if (camera)
    notification_measurement_ = performance::CaptureNotificationMeasurement::configured();
  if (count == 0U || !cuda_.valid() || (camera && screen_transfer))
    throw std::invalid_argument("Live ingress requires fixed slots and a CUDA owner");
  try {
    auto scope = cuda_.scope();
    if (!scope)
      throw std::runtime_error("enter Live ingress CUDA scope");
    // First-use kernel loading can synchronize the context. Complete it before
    // any producer stream can be waiting for an external completion.
    if (scope.Record(detail::prepare_frame_publication()) != cudaSuccess)
      throw std::runtime_error("prepare Live publication kernel");
    const auto allocating = screen_transfer && common::logging::enabled(spdlog::level::trace)
                                ? system::steady_clock_now_ns()
                                : 0;
    // Separate control allocation. Failure to reserve it leaves ordinary
    // source events and the host path available.
    auto publication =
        std::make_shared<LiveRetainedCudaStorage>(cuda_.device(), cuda_.release_status());
    auto& allocation = publication->handles().allocation;
    const auto prepared = allocation.Replace(
        [count](void*& address) {
          return cudaMalloc(&address, sizeof(detail::DeviceFrameAdmission) +
                                          sizeof(detail::DeviceFrameGeneration) * count);
        },
        cudaFree);
    if (prepared.allocation_failed() && prepared.failure == cudaErrorMemoryAllocation) {
      const auto pending = cudaGetLastError();
      if (pending != prepared.failure && scope.Record(pending) != cudaSuccess)
        throw std::runtime_error("prepare Live publication");
    } else if (scope.RecordReplacement(prepared) != cudaSuccess)
      throw std::runtime_error("initialize Live producer admission");
    auto* admission = static_cast<detail::DeviceFrameAdmission*>(allocation.active());
    for (std::uint32_t index = 0; index < count; ++index) {
      DeviceSlot& slot = slots_[index];
      slot.completed = ready_signal_;
      slot.index = index;
      slot.published = std::make_shared<PublishedFrame>();
      if (!screen_transfer) {
        auto storage =
            std::make_shared<LiveRetainedCudaStorage>(cuda_.device(), cuda_.release_status());
        slot.published->allocation = storage;
        auto& handles = storage->handles();
        create_transfer_handles(scope, handles);
        slot.stream = handles.stream;
        slot.ready = handles.event;
        if (!camera || camera->format.transport != capture::CaptureTransport::UsbVramDma)
          slot.pixels = reinterpret_cast<CUdeviceptr>(allocate_pitched(
              scope, handles, slot.pitch_bytes, std::size_t(capacity.width) * 3, capacity.height));
      } else {
        slot.pitch_bytes = screen_transfer->direct_pool()
                               ? std::size_t{capacity.width} * 3
                               : (std::size_t(capacity.width) * 3 + 255) & ~std::size_t{255};
        try {
          slot.target = screen_transfer->allocate(capacity, slot.pitch_bytes);
        } catch (const gpu::CudaError& error) {
          static_cast<void>(scope.Allocation(error.status()));
          throw;
        }
        slot.pixels = reinterpret_cast<CUdeviceptr>(slot.target->bgr);
        slot.stream = slot.target->stream;
        slot.ready = slot.target->ready;
        slot.published->allocation = slot.target;
      }
      if (admission) {
        if (!index && (scope.Record(cudaMemsetAsync(admission, 0, sizeof(*admission),
                                                    slot.stream)) != cudaSuccess ||
                       scope.Record(cudaStreamSynchronize(slot.stream)) != cudaSuccess))
          throw std::runtime_error("initialize Live producer words");
        slot.admission = admission;
        slot.generation = reinterpret_cast<detail::DeviceFrameGeneration*>(admission + 1) + index;
        slot.published->publication = publication;
      }
      if (auto* window = performance::LiveMeasurement::active())
        ++window->counters[performance::CounterMetric::ingress_slot_allocations];
    }
    if (camera)
      common::logging::observe("live", spdlog::level::debug, [&](auto& log) {
        std::size_t retained_bytes = 0;
        for (const auto& slot : std::span(slots_.get(), slot_count_))
          retained_bytes += slot.pitch_bytes * capacity.height;
        log.debug(
            R"({{"event":"live.camera.retained_storage","device":{},"width":{},"height":{},"slots":{},"bytes":{}}})",
            cuda_.device(), capacity.width, capacity.height, count, retained_bytes);
      });
    if (allocating)
      common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
        log.trace(
            R"({{"event":"live.screen.ingress_allocated","storage":"pitched_bgr","extent":[{},{}],"slots":{},"started_ns":{},"allocated_ns":{}}})",
            capacity.width, capacity.height, count, allocating, system::steady_clock_now_ns());
      });
  } catch (...) {
    release_resources();
    throw;
  }
}

LiveVideoIngress::~LiveVideoIngress() {
  release_resources();
}

cudaError_t LiveVideoIngress::DeviceSlot::record_ready() noexcept {
  if (generation) {
    const bool observe = performance::GpuMeasurement::configured() &&
                         performance::LiveMeasurement::configured()->selected_window();
    const auto status = detail::produce_frame(
        generation,
        {admission, reinterpret_cast<const std::uint8_t*>(pixels), metadata.arrival.session,
         metadata.short_frame ? 0U : metadata.arrival.ordinal},
        observe, stream);
    if (status != cudaSuccess)
      return status;
  }
  return cudaEventRecord(ready, stream);
}

cudaError_t LiveVideoIngress::DeviceSlot::enqueue_completion() noexcept {
  return cudaLaunchHostFunc(stream, CompleteSlot, this);
}

cudaError_t LiveVideoIngress::DeviceSlot::record_and_enqueue() noexcept {
  const auto status = record_ready();
  return status == cudaSuccess ? enqueue_completion() : status;
}

void LiveVideoIngress::ScrubProduct(DeviceSlot& slot) noexcept {
  slot.metadata = {};
  slot.phone_surface.reset();
  if (slot.published.use_count() == 1)
    slot.published->source = {};
}

void LiveVideoIngress::publish_slot(DeviceSlot& slot, const SlotState published) noexcept {
  slot.screen_proof.reset();
  if (published == SlotState::Terminal) {
    if (slot.writing)
      slot.writing.Quarantine();
    if (slot.published->source.lease)
      slot.published->source.lease.Quarantine();
  } else if (slot.writing) {
    // The stream was settled by settle(), without publishing this frame.
    try {
      slot.writing.Complete({.original = true});
    } catch (...) {
      publish_live_slot_state(slot.state, SlotState::Terminal);
      return;
    }
  }
  publish_latest_live_owner_slot(latest_, slot.index, slot.state, published,
                                 [&slot] noexcept { ScrubProduct(slot); });
}

void LiveVideoIngress::settle() noexcept {
  running_.store(false, std::memory_order_release);
  latest_.store(-1, std::memory_order_release);
  if (camera_) {
    settle_camera_hosts();
    for (auto& credit : std::span(camera_->credits.get(), camera_->depth))
      if (credit.graph == this)
        retire_output(credit);
  }
  auto scope = cuda_.scope();
  for (std::uint32_t i = 0; slots_ && i < slot_count_; ++i) {
    auto& slot = slots_[i];
    if (slot_state_is(slot.state, SlotState::Terminal))
      continue;
    const auto status = !slot.stream ? cudaSuccess
                        : scope      ? scope.Record(cudaStreamSynchronize(slot.stream))
                                     : scope.status();
    if (status != cudaSuccess)
      publish_slot(slot, SlotState::Terminal);
    else if (!slot_state_is(slot.state, SlotState::Acquired) &&
             claim_live_slot_retirement(slot.state))
      publish_slot(slot, SlotState::Free);
  }
  screen_slot_ = nullptr;
  phone_conversions_ = 0;
}

LiveVideoIngress::DeviceSlot* LiveVideoIngress::reserve() noexcept {
  for (std::uint32_t i = 0; i < slot_count_; ++i) {
    auto& slot = slots_[i];
    if (slot.published.use_count() == 1 &&
        transition_slot_state(slot.state, SlotState::Acquired, SlotState::Uploading)) {
      ScrubProduct(slot);
      return &slot;
    }
  }
  const auto reserved = reserve_live_slot(slots_.get(), slot_count_, &latest_);
  if (reserved.replaced) {
    performance::SourceMeasurement::record(reserved.slot->metadata.arrival,
                                           performance::SourceDisposition::IngressReplaced);
    ScrubProduct(*reserved.slot);
    if (auto* window = performance::LiveMeasurement::active())
      ++window->counters[performance::CounterMetric::ingress_replaced];
  }
  return reserved.slot;
}

void LiveVideoIngress::observe_drop(capture::SourceArrival arrival,
                                    const char* reason) const noexcept {
  common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
    std::array<std::uint32_t, 6> states{};
    for (const auto& slot : std::span(slots_.get(), slot_count_)) {
      const auto state = slot.state.load(std::memory_order_acquire);
      if (state < states.size())
        ++states[state];
    }
    const auto credits =
        camera_ ? std::ranges::count_if(std::span(camera_->credits.get(), camera_->depth),
                                        [](const auto& credit) { return credit.graph != nullptr; })
                : 0;
    log.trace(
        R"({{"event":"live.ingress.drop","session":{},"source_ordinal":{},"reason":"{}","newest_sequence":{},"latest_slot":{},"slot_count":{},"states":[{},{},{},{},{},{}],"credits_held":{},"credit_count":{}}})",
        arrival.session, arrival.ordinal, reason, newest_sequence_,
        latest_.load(std::memory_order_acquire), slot_count_, states[0], states[1], states[2],
        states[3], states[4], states[5], credits, camera_ ? camera_->depth : 0);
  });
}

capture::Status LiveVideoIngress::DeviceSlot::reserve_conversion(
    gpu::DeviceDmaPool* pool, VisualExtent extent, gpu::DmaSourceKey key, std::uint64_t epoch,
    std::stop_token stop, gpu::SourceChannels order) {
  /// Classifies conversion pressure separately from unsupported layouts and lost pool access.
  using capture::StatusCode;
  if (!pool || !pool->current_context())
    return {StatusCode::kInternalError, "lost local capture source mapping"};
  const auto bytes =
      common::math::pitched_span_bytes(extent.height, pitch_bytes, std::size_t{extent.width} * 3);
  if (!bytes || bytes > gpu::kDmaSlotBytes)
    return {StatusCode::kUnsupported, "sampled BGR layout exceeds source capacity"};
  key.useful_bytes = static_cast<std::uint32_t>(bytes);
  // USB has already published its wire format. A required decode/resize has
  // a distinct checked destination and must not supersede original arrival.
  const gpu::DmaRequest request{
    .key = key,
    .view = {{gpu::SourceLayout::Packed, order, gpu::SourceElement::U8, extent.width, extent.height,
              static_cast<unsigned>(pitch_bytes)},
             0,
             key.useful_bytes},
    .padded_bytes = gpu::kDmaSlotBytes,
    .producer = epoch ? gpu::DmaProducer::Desktop : gpu::DmaProducer::Cuda,
    .producer_epoch = epoch};
  try {
    while (!stop.stop_requested()) {
      if (!epoch) {
        if (!writing)
          return {StatusCode::kInternalError, "missing coupled conversion grant"};
        writing.BindDestination(request);
      } else
        writing = pool->Reserve(request);
      if (!writing) {
        // Avoid waiting for a logical reader with a dequeued source held.
        if (pool->available())
          return {StatusCode::kNotReady, {}};
        return {StatusCode::kInternalError, "capture DMA admission lost"};
      }
      if (auto access = writing.TrySubmitDeferred()) {
        pixels = access->address;
        published->source.owner = pool;
        return {};
      }
      // Return the dequeued producer before yielding to pressure. A later
      // admission can retry once capacity changes, with no partial grant held.
      writing = {};
      if (!pool->available())
        break;
      if (stop.stop_requested())
        break;
      return {StatusCode::kNotReady, {}};
    }
  } catch (const std::exception& error) {
    writing = {};
    return {StatusCode::kInternalError, error.what()};
  }
  writing = {};
  if (!stop.stop_requested())
    return {StatusCode::kInternalError, "capture DMA callback reservation revoked"};
  return {StatusCode::kPermissionCancelled, {}};
}

bool LiveVideoIngress::ingest_camera(LiveOutputGeometry output, std::uint64_t ingress_wake_ns,
                                     std::stop_token stop) {
  if (!running() || camera_->unconfirmed != cudaSuccess)
    return false;
  capture::FilledCaptureSlotLease lease;
  auto& camera = camera_->camera;
  const auto taken = camera.try_take_filled(&lease);
  if (!taken.ok()) {
    if (taken.code != capture::StatusCode::kNotReady)
      publish_failure(taken);
    return false;
  }
  const bool direct = lease.transport() != capture::CaptureTransport::V4l2;
  if (!direct && notification_measurement_)
    notification_measurement_->observe(lease.capture_ns());
  common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
    log.trace(
        R"({{"event":"live.camera.ingress_acquired","session":{},"frame":{},"wait_return_ns":{},"acquired_ns":{}}})",
        lease.identity().session, lease.sequence(), ingress_wake_ns, system::steady_clock_now_ns());
  });
  const auto region = output.capture.sampled;
  const auto& format = camera_->format;
  const VisualExtent source_extent{format.width, format.height};
  const bool reduced = output.extent != VisualExtent{region.width, region.height};
  const auto pixels = format.pixels();
  const bool nv12 = pixels.format == V4L2_PIX_FMT_NV12;
  const bool vram = lease.transport() == capture::CaptureTransport::UsbVramDma;
  const bool staged = !vram && (nv12 || reduced);
  auto credits = std::span(camera_->credits.get(), camera_->depth);
  if (staged && camera_->staging_depth)
    credits = credits.first(camera_->staging_depth);
  auto available = std::ranges::find(credits, nullptr, &CameraTransfers::Credit::graph);
  auto* slot = available != credits.end() ? reserve() : nullptr;
  const auto return_unsubmitted = [&] {
    publish_failure(camera.return_after_h2d(std::move(lease)));
    if (slot)
      publish_slot(*slot, SlotState::Free);
  };
  if (!slot) {
    observe_drop(lease.arrival(), available == credits.end() ? "transfer_credit" : "ingress_slot");
    if (performance_)
      performance_->ingress_dropped();
    return_unsubmitted();
    return true;
  }
  if (lease.pixel_format() != pixels.format || lease.stride_bytes() != pixels.stride ||
      lease.bytes() != pixels.bytes || !region.fits_within(source_extent) ||
      !output.extent.fits_within(capacity_) || output.capture.source_extent != source_extent ||
      output.capture.identity.session != lease.identity().session ||
      (reduced &&
       (!output.capture.preview || region != VisualRegion{0, 0, format.width, format.height} ||
        (!vram && !available->upload) ||
        !output.extent.fits_within({region.width, region.height})))) {
    return_unsubmitted();
    publish_failure({capture::StatusCode::kUnsupported,
                     "Live camera geometry exceeds its admitted source or receiver"});
    return false;
  }
  auto scope = cuda_.scope();
  if (!scope) {
    return_unsubmitted();
    return false;
  }
  auto destination = lease.take_conversion();
  if (vram && (nv12 || reduced)) {
    slot->writing = std::move(destination);
    slot->pitch_bytes = std::size_t(output.extent.width) * 3;
    auto status = slot->reserve_conversion(
        lease.source_pool(), output.extent,
        {.generation = lease.identity().generation, .sample = lease.sequence()}, 0, stop,
        camera_->color.order);
    if (!status.ok()) {
      if (status.code == capture::StatusCode::kNotReady)
        observe_drop(lease.arrival(), "conversion_capacity");
      return_unsubmitted();
      if (status.code == capture::StatusCode::kNotReady) {
        if (performance_)
          performance_->ingress_dropped();
        return true;
      }
      if (!stop.stop_requested())
        publish_failure(std::move(status));
      return false;
    }
  }
  auto& credit = *available;
  credit.host_ready = nullptr;
  credit.graph = this;
  credit.output = slot;
  credit.check_upload.store(false, std::memory_order_relaxed);
  credit.host = std::move(lease);
  slot->metadata = DeviceFrameMetadata::Captured(credit.host);
  slot->metadata.requested_order = camera_->color.order;
  if (nv12 || reduced)
    slot->metadata.clean_order = camera_->color.order;
  slot->metadata.region = {0, 0, output.extent.width, output.extent.height};
  slot->metadata.capture = output.capture;
  credit.staged_upload = staged ? credit.upload->handles().stream : nullptr;
  const auto upload = staged ? credit.staged_upload : slot->stream;
  auto* bgr = reinterpret_cast<std::uint8_t*>(slot->pixels);
  auto* staging =
      staged ? static_cast<std::uint8_t*>(credit.upload->handles().allocation.active()) : nullptr;
  const auto source_pitch = credit.host.stride_bytes();
  auto conversion = camera_->color;
  const auto copy = [&](void* dst, std::size_t pitch, std::size_t offset, std::size_t bytes,
                        std::size_t rows) {
    const auto touched = common::math::pitched_span_bytes(rows, source_pitch, bytes);
    if (!touched || offset > credit.host.bytes() || touched > credit.host.bytes() - offset)
      return scope.Record(cudaErrorInvalidValue);
    const auto copied = scope.Record(
        cudaMemcpy2DAsync(dst, pitch, credit.host.data() + offset, source_pitch, bytes, rows,
                          direct ? cudaMemcpyDeviceToDevice : cudaMemcpyHostToDevice, upload));
    common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
      log.trace(
          R"({{"event":"{}","session":{},"frame":{},"submit_return_ns":{},"offset":{},"row_bytes":{},"rows":{},"source_pitch":{},"destination_pitch":{},"cuda_status":{}}})",
          direct ? "live.camera.d2d_submission" : "live.camera.h2d_submission",
          slot->metadata.frame.session, slot->metadata.frame.sequence,
          system::steady_clock_now_ns(), offset, bytes, rows, source_pitch, pitch,
          static_cast<int>(copied));
    });
    if (copied == cudaSuccess) {
      if (auto* window = performance::LiveMeasurement::active()) {
        if (!direct)
          window->copies[performance::CopyMetric::camera_h2d].add(bytes, rows);
        else if (auto* usb = performance::UsbCaptureMeasurement::configured())
          usb->work(capture::UsbWork::DeviceCopy, system::steady_clock_now_ns(), bytes * rows);
      }
    }
    return copied;
  };
  cudaError_t failure =
      direct ? scope.Record(camera.wait_for_pixels(credit.host, upload)) : cudaSuccess;
  if (failure != cudaSuccess) {
    static_cast<void>(return_host(credit, cudaSuccess));
    retire_output(credit);
    return false;
  }
  if (vram && !nv12 && !reduced) {
    auto& read = slot->published->source;
    read = credit.host.take_source();
    const auto offset = std::size_t{region.y} * source_pitch + std::size_t{region.x} * 3;
    const auto span = common::math::pitched_span_bytes(region.height, source_pitch,
                                                       std::size_t{region.width} * 3);
    if (!read || !span || offset >= credit.host.bytes() || span > credit.host.bytes() - offset)
      failure = scope.Record(cudaErrorInvalidValue);
    else {
      slot->pitch_bytes = source_pitch;
      slot->pixels = read.address + offset;
    }
  } else if (vram) {
    const auto* base = credit.host.data();
    conversion.source_x = region.x;
    conversion.source_y = region.y;
    if (nv12)
      conversion.assign_nv12(base, source_pitch, base + source_pitch * format.height, source_pitch);
    else
      conversion.assign_packed<frameworks::gpu::SourceChannels::Bgr>(base, source_pitch);
  } else if (nv12) {
    conversion.source_x = region.x & 1U;
    conversion.source_y = region.y & 1U;
    const auto width = (region.width + conversion.source_x + 1U) & ~1U;
    const auto height = (region.height + conversion.source_y + 1U) & ~1U;
    const auto x = region.x - conversion.source_x, y = region.y - conversion.source_y;
    auto* chroma = staging + credit.pitch * height;
    if (region == VisualRegion{0, 0, format.width, format.height}) {
      failure = copy(staging, credit.pitch, 0, width, height + height / 2);
    } else {
      failure = copy(staging, credit.pitch, std::size_t{y} * source_pitch + x, width, height);
      if (failure == cudaSuccess)
        failure = copy(chroma, credit.pitch,
                       (std::size_t{format.height} + y / 2) * source_pitch + x, width, height / 2);
    }
    conversion.assign_nv12(staging, credit.pitch, chroma, credit.pitch);
  } else {
    const auto source_y = format.bottom_up ? format.height - region.y - region.height : region.y;
    failure = copy(staged ? staging : bgr, staged ? credit.pitch : slot->pitch_bytes,
                   source_y * source_pitch + std::size_t{region.x} * 3,
                   std::size_t{region.width} * 3, region.height);
    if (failure == cudaSuccess && format.bottom_up)
      failure = scope.Record(
          static_cast<cudaError_t>(imaging::raster::launch_bgr_vertical_flip_in_place_pitched(
              staged ? staging : bgr, staged ? credit.pitch : slot->pitch_bytes, region.width,
              region.height, reinterpret_cast<std::uintptr_t>(upload))));
    if (staged)
      conversion.assign_packed<frameworks::gpu::SourceChannels::Bgr>(staging, credit.pitch);
  }
  if (staged && failure == cudaSuccess) {
    auto event = credit.upload->handles().event;
    failure = scope.Record(cudaEventRecord(event, upload));
    if (failure == cudaSuccess) {
      credit.host_ready = event;
      failure = scope.Record(cudaStreamWaitEvent(slot->stream, event, 0));
    }
    if (failure == cudaSuccess)
      failure = scope.Record(cudaLaunchHostFunc(upload, CompleteUpload, &credit));
  }
  if (nv12 || reduced) {
    if (reduced) {
      conversion.source_width = region.width;
      conversion.source_height = region.height;
    }
    if (failure == cudaSuccess)
      failure = scope.Record(video::convert_video_packed(conversion, output.extent.width,
                                                         output.extent.height, bgr,
                                                         slot->pitch_bytes, slot->stream));
    if (failure == cudaSuccess && vram)
      if (auto* window = performance::LiveMeasurement::active())
        window->copies[performance::CopyMetric::camera_conversion].add(output.extent.width * 3UL,
                                                                       output.extent.height);
  }
  if (failure == cudaSuccess)
    failure = scope.Record(slot->record_ready());
  if (failure == cudaSuccess) {
    auto pending = camera.mark_h2d_completion_pending(credit.host);
    if (!pending.ok()) {
      publish_failure(std::move(pending));
      settle_failed_submission(credit);
      return false;
    }
    failure = scope.Record(slot->enqueue_completion());
  }
  if (failure != cudaSuccess) {
    settle_failed_submission(credit);
    return false;
  }
  return true;
}

void LiveVideoIngress::ingest_phone(const PhonePicture& picture, LiveOutputGeometry output,
                                    gpu::SourceChannels order) {
  // The source is still in the previous view until the authenticated switch.
  // A cropped picture can only satisfy its own selection, never a full preview.
  if (picture.transmitted.valid() && picture.transmitted != output.capture.sampled)
    return;
  auto* slot = phone_conversions_ < kPhoneConversions && running() ? reserve() : nullptr;
  if (!slot) {
    observe_drop(picture.arrival, "phone_conversion_busy");
    if (performance_)
      performance_->ingress_dropped();
    return;
  }
  auto scope = cuda_.scope();
  if (!scope || !output.extent.fits_within(capacity_) ||
      picture.extent != output.capture.source_extent) {
    publish_slot(*slot, SlotState::Free);
    throw std::runtime_error("Phone conversion exceeds the admitted Live surface");
  }
  slot->metadata = {
    .frame = {picture.arrival.session, picture.arrival.ordinal},
    .capture_sequence = picture.arrival.ordinal,
    .capture_identity = {picture.arrival.session, output.capture.identity.generation},
    .clean_order = order,
    .requested_order = order,
    .region = {0, 0, output.extent.width, output.extent.height},
    .capture = output.capture,
    .captured_ns = picture.arrival.monotonic_ns,
    .produced_ns = picture.arrival.monotonic_ns,
    .arrival = picture.arrival};
  slot->phone_surface = picture.surface;
  ++phone_conversions_;
  if (scope.Record(picture.convert(output.capture.sampled,
                                   reinterpret_cast<std::uint8_t*>(slot->pixels), slot->pitch_bytes,
                                   slot->stream, order)) != cudaSuccess ||
      scope.Record(slot->record_and_enqueue()) != cudaSuccess) {
    // settle() must prove completion before releasing the decoder surface.
    throw std::runtime_error("Phone GPU conversion failed");
  }
}

void LiveVideoIngress::complete_phone() {
  if (!phone_conversions_)
    return;
  for (auto& slot : std::span(slots_.get(), slot_count_)) {
    if (!slot.phone_surface || !slot_state_is(slot.state, SlotState::Completing))
      continue;
    slot.phone_surface.reset();
    --phone_conversions_;
    publish_ready(slot);
  }
}

void LiveVideoIngress::refuse_direct(DeviceSlot& slot, capture::Status status) noexcept {
  // Only an untouched or physically settled submission reaches this path.
  screen_slot_ = nullptr;
  publish_slot(slot, SlotState::Free);
  if (!automatic_direct_ || slot_state_is(slot.state, SlotState::Terminal))
    publish_failure(std::move(status));
  else {
    screen_refusal_ = std::move(status.message);
    ready_signal_->notify();
  }
}

bool LiveVideoIngress::ingest_screen(capture::ScreenFrameLease lease, ScreenFrameTransfer& transfer,
                                     LiveOutputGeometry output, LiveFrameId frame,
                                     std::stop_token stop, gpu::SourceChannels order) {
  if (!running() || !lease || stop.stop_requested())
    return false;
  if (screen_slot_) {
    common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
      const auto& pending = *screen_slot_;
      if (!slot_state_is(pending.state, SlotState::Uploading))
        return;
      // Observe the already-recorded completion without waiting or changing
      // ownership. This separates a pending GPU write from late host notification.
      const auto observed = system::steady_clock_now_ns();
      const auto status = cudaEventQuery(pending.ready);
      log.trace(
          R"({{"event":"live.screen.pending","session":{},"frame":{},"sequence":{},"next_sequence":{},"accepted_ns":{},"observed_ns":{},"ready_status":{}}})",
          pending.metadata.frame.session, pending.metadata.frame.sequence,
          pending.metadata.capture_sequence, lease.frame().sequence, pending.screen_accepted_ns,
          observed, static_cast<int>(status));
    });
    return false;
  }
  const auto& source = lease.frame();
  if (source.arrival.ingress_ns)
    lease.observe_transfer_attempt();
  auto* slot = reserve();
  if (!slot)
    return false;
  slot->screen_epoch = source.withdrawn;
  slot->screen_stop = stop;
  // The retained PipeWire image can outlive direct admission. Its format
  // epoch still applies, but ordinary copies do not borrow the DMA pool.
  slot->screen_route = transfer.direct_pool() ? source.route_withdrawn : std::stop_token{};
  slot->screen_proof = transfer.direct_pool() ? source.proof : std::nullopt;
  const auto extent = output.extent;
  slot->metadata = {.frame = frame,
                    .capture_sequence = source.sequence,
                    .capture_identity = source.geometry.identity,
                    .clean_order = order,
                    .requested_order = order,
                    .region = {0, 0, extent.width, extent.height},
                    .capture = output.capture,
                    .captured_ns = source.capture_ns,
                    .produced_ns = source.produced_ns,
                    .arrival = source.arrival};
  slot->metadata.desktop_transfer(transfer.direct_pool() != nullptr, source.neutral);
  auto scope = cuda_.scope();
  if (!scope) {
    publish_slot(*slot, SlotState::Terminal);
    return true;
  }
  slot->screen_accepted_ns =
      (common::logging::enabled(spdlog::level::trace) || performance::LiveMeasurement::active())
          ? system::steady_clock_now_ns()
          : 0;
  const auto sequence = source.sequence;
  std::uint8_t* destination{};
  if (auto* pool = transfer.direct_pool()) {
    auto grant = slot->reserve_conversion(pool, extent,
                                          {.generation = source.format_epoch, .sample = sequence},
                                          transfer.producer_epoch(), stop, order);
    if (!grant.ok()) {
      if (grant.code == capture::StatusCode::kUnsupported) {
        refuse_direct(*slot, std::move(grant));
        return true;
      }
      publish_slot(*slot, SlotState::Free);
      if (grant.code == capture::StatusCode::kNotReady) {
        if (performance_)
          performance_->ingress_dropped();
      } else if (!stop.stop_requested())
        publish_failure(std::move(grant));
      return true;
    }
    destination = reinterpret_cast<std::uint8_t*>(slot->pixels);
  }
  if (slot->screen_proof && !slot->screen_proof->current()) {
    refuse_direct(*slot, {capture::StatusCode::kStreamError, "desktop DMA admission withdrawn"});
    return true;
  }
  if (slot->screen_withdrawn()) {
    if (slot->writing)
      slot->writing.Complete({.original = true});
    publish_slot(*slot, SlotState::Free);
    return true;
  }
  auto [status, disposition] =
      transfer.submit(std::move(lease), output.capture.sampled,
                      {slot->target, extent.width, extent.height, destination, order,
                       destination ? &slot->writing : nullptr},
                      stop);
  if (!status.ok()) {
    observe_screen_transfer(frame, "submit", status);
    if (disposition != ScreenDisposition::Uncertain &&
        status.code == capture::StatusCode::kPermissionCancelled && !stop.stop_requested() &&
        slot->screen_proof && !slot->screen_proof->current()) {
      refuse_direct(*slot, {capture::StatusCode::kStreamError, "desktop DMA admission withdrawn"});
      return true;
    }
    if (disposition != ScreenDisposition::Uncertain && transfer.direct_pool() &&
        (status.code == capture::StatusCode::kUnsupported ||
         status.code == capture::StatusCode::kCapacityRefused)) {
      refuse_direct(*slot, std::move(status));
      return true;
    }
    publish_slot(
        *slot, disposition == ScreenDisposition::Uncertain ? SlotState::Terminal : SlotState::Free);
    const bool cancelled =
        status.code == capture::StatusCode::kPermissionCancelled && slot->screen_withdrawn();
    if (disposition == ScreenDisposition::Uncertain ||
        (status.code != capture::StatusCode::kUnsupported && !cancelled))
      publish_failure(std::move(status));
    return true;
  }
  if (scope.Record(slot->record_and_enqueue()) != cudaSuccess) {
    publish_slot(*slot, SlotState::Terminal);
  } else {
    screen_slot_ = slot;
    if (slot->screen_accepted_ns)
      common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
        log.trace(
            R"({{"event":"live.screen.accepted","session":{},"frame":{},"sequence":{},"accepted_ns":{}}})",
            frame.session, frame.sequence, sequence, slot->screen_accepted_ns);
      });
  }
  return true;
}

void LiveVideoIngress::complete_screen(ScreenFrameTransfer& transfer) {
  if (!screen_slot_ || !slot_state_is(screen_slot_->state, SlotState::Completing))
    return;
  auto& slot = *screen_slot_;
  auto scope = cuda_.scope();
  std::optional<ScreenTransferTiming> timing;
  if (slot.screen_accepted_ns)
    timing.emplace();
  const auto settling = timing ? system::steady_clock_now_ns() : 0;
  auto status = scope ? transfer.settle(timing ? &*timing : nullptr)
                      : transfer.lose_authority(scope.status());
  if (timing) {
    timing->settling = settling;
    timing->settled = system::steady_clock_now_ns();
  }
  observe_screen_transfer(slot.metadata.frame, "settle", status);
  if (!status.ok()) {
    screen_slot_ = nullptr;
    publish_slot(slot, SlotState::Terminal);
    publish_failure(std::move(status));
    return;
  }
  const auto epoch = transfer.producer_epoch();
  const bool epoch_changed =
      slot.writing && (!epoch || slot.writing.grant().request.producer_epoch != epoch);
  if (slot.writing && (epoch_changed || !transfer.publication_current())) {
    screen_slot_ = nullptr;
    publish_slot(slot, SlotState::Free);
    publish_failure({capture::StatusCode::kStreamError,
                     epoch_changed ? "desktop DMA producer epoch changed"
                                   : "desktop DMA publication backing lost"});
    return;
  }
  if (slot.writing && slot.screen_proof && !slot.screen_proof->current()) {
    refuse_direct(slot, {capture::StatusCode::kStreamError, "desktop DMA admission withdrawn"});
    return;
  }
  if (slot.screen_withdrawn()) {
    if (slot.writing)
      slot.writing.Complete({.original = true, .visible = true});
    screen_slot_ = nullptr;
    publish_slot(slot, SlotState::Free);
    return;
  }
  publish_ready(slot, timing ? &*timing : nullptr);
}

void CUDART_CB LiveVideoIngress::CompleteSlot(void* context) noexcept {
  auto& slot = *static_cast<DeviceSlot*>(context);
  // The slot and its detached wake route survive unconfirmed callbacks.
  slot.gpu_ready_ns = system::steady_clock_now_ns();
  complete_live_upload(slot);
}

void CUDART_CB LiveVideoIngress::CompleteUpload(void* context) noexcept {
  auto& credit = *static_cast<CameraTransfers::Credit*>(context);
  credit.check_upload.store(true, std::memory_order_release);
  credit.wake->notify();
}

bool LiveVideoIngress::return_host(CameraTransfers::Credit& credit, cudaError_t status) noexcept {
  if (!credit.host.valid())
    return true;
  auto& camera = camera_->camera;
  const auto returned = status == cudaSuccess
                            ? camera.return_after_h2d(std::move(credit.host))
                            : camera.retire_unconfirmed_h2d(std::move(credit.host), status);
  if (!returned.ok())
    publish_failure(returned);
  return returned.ok();
}

void LiveVideoIngress::settle_camera_hosts() noexcept {
  if (!camera_)
    return;
  for (auto& credit : std::span(camera_->credits.get(), camera_->depth)) {
    if (credit.graph != this || !credit.host.valid())
      continue;
    auto scope = cuda_.scope();
    const auto stream = credit.staged_upload ? credit.staged_upload : credit.output->stream;
    const auto status =
        scope ? scope.Record(credit.host_ready ? cudaEventSynchronize(credit.host_ready)
                                               : cudaStreamSynchronize(stream))
              : scope.status();
    const bool returned = return_host(credit, status);
    if (status != cudaSuccess && camera_->unconfirmed == cudaSuccess)
      camera_->unconfirmed = status;
    if (!returned || status != cudaSuccess)
      publish_slot(*credit.output, SlotState::Terminal);
  }
}

void LiveVideoIngress::complete_camera(bool finish_outputs) {
  if (finish_outputs)
    settle_camera_hosts();
  for (auto& credit : std::span(camera_->credits.get(), camera_->depth)) {
    if (credit.graph != this)
      continue;
    if (slot_state_is(credit.output->state, SlotState::Terminal))
      continue;
    if (finish_outputs && !slot_state_is(credit.output->state, SlotState::Completing)) {
      auto scope = cuda_.scope();
      const auto status =
          scope ? scope.Record(cudaStreamSynchronize(credit.output->stream)) : scope.status();
      if (status != cudaSuccess) {
        if (camera_->unconfirmed == cudaSuccess)
          camera_->unconfirmed = status;
        publish_slot(*credit.output, SlotState::Terminal);
        continue;
      }
    }
    const auto ready = slot_state_is(credit.output->state, SlotState::Completing);
    bool copied = ready;  // A completed conversion has read after this upload event.
    if (!ready && credit.host.valid() && credit.staged_upload &&
        credit.check_upload.exchange(false, std::memory_order_acq_rel)) {
      // A late notification from a prior use can only prompt a query. The event
      // on this submission proves the last H2D independently of conversion.
      auto scope = cuda_.scope();
      const auto query = scope ? cudaEventQuery(credit.host_ready) : scope.status();
      if (query != cudaSuccess && query != cudaErrorNotReady) {
        static_cast<void>(scope.Record(query));
        settle_failed_submission(credit);
        continue;
      }
      copied = query == cudaSuccess;
    }
    if (copied && !return_host(credit, cudaSuccess)) {
      settle_failed_submission(credit);
      continue;
    }
    if (!ready || credit.host.valid())
      continue;
    publish_ready(*credit.output);
    credit.release_output();
  }
}

void LiveVideoIngress::publish_ready(DeviceSlot& slot,
                                     const ScreenTransferTiming* timing) noexcept {
  const bool desktop = screen_slot_ == &slot;
  if (!running_.load(std::memory_order_acquire) ||
      slot.metadata.frame.sequence <= newest_sequence_ || (desktop && slot.screen_withdrawn())) {
    observe_drop(slot.metadata.arrival, !running_.load(std::memory_order_relaxed) ? "run_closed"
                                        : slot.metadata.frame.sequence <= newest_sequence_
                                            ? "completion_order"
                                            : "desktop_withdrawn");
    if (running_.load(std::memory_order_relaxed) && performance_)
      performance_->ingress_dropped();
    if (desktop)
      screen_slot_ = nullptr;
    publish_slot(slot, SlotState::Free);
    return;
  }
  if (slot.writing) {
    try {
      auto& output = slot.published->source;
      if (desktop && slot.screen_proof && !slot.screen_proof->current()) {
        refuse_direct(slot, {capture::StatusCode::kStreamError, "desktop DMA admission withdrawn"});
        return;
      }
      output.lease =
          slot.writing.PublishAndRead({.original = true, .visible = true, .valid_payload = true});
      output.address = slot.pixels;
      slot.screen_proof.reset();
    } catch (const std::exception& error) {
      publish_slot(slot, SlotState::Terminal);
      publish_failure({capture::StatusCode::kInternalError, error.what()});
      return;
    }
  }
  if (auto* window = performance::LiveMeasurement::active()) {
    const auto occupied =
        std::ranges::count_if(std::span(slots_.get(), slot_count_), [](const auto& item) {
          return !slot_state_is(item.state, SlotState::Free) &&
                 !(slot_state_is(item.state, SlotState::Acquired) &&
                   item.published.use_count() == 1);
        });
    window->counters[performance::CounterMetric::ingress_occupancy_peak_at_publication].fetch_max(
        occupied, std::memory_order_relaxed);
  }
  std::uint64_t published_ns{};
  newest_sequence_ = slot.metadata.frame.sequence;
  const auto previous = latest_.load(std::memory_order_acquire);
  if (previous >= 0 && previous != static_cast<int>(slot.index) &&
      claim_live_slot(slots_[previous].state, SlotState::Published)) {
    performance::SourceMeasurement::record(slots_[previous].metadata.arrival,
                                           performance::SourceDisposition::IngressReplaced);
    if (auto* window = performance::LiveMeasurement::active())
      ++window->counters[performance::CounterMetric::ingress_replaced];
    publish_slot(slots_[previous], SlotState::Free);
  }
  publish_live_slot_state(slot.state, SlotState::Published);
  latest_.store(static_cast<int>(slot.index), std::memory_order_release);
  if (timing) {
    published_ns = system::steady_clock_now_ns();
    if (auto* sample = performance::AnalysisMeasurement::source(slot.metadata.arrival)) {
      /// Identifies desktop transfer and publication intervals for optional per-frame observations.
      using enum performance::AnalysisDuration;
      if (timing->settling && timing->settled >= timing->settling)
        sample->durations[desktop_return_wall].add(timing->settled - timing->settling);
      if (timing->settled && published_ns >= timing->settled)
        sample->durations[desktop_publication].add(published_ns - timing->settled);
      constexpr std::array stages{desktop_map_gpu, desktop_sample_gpu, desktop_unmap_gpu};
      for (unsigned i = 0; i < stages.size(); ++i)
        if (timing->cuda_ms[i] > 0)
          sample->durations[stages[i]].add(
              static_cast<std::uint64_t>(timing->cuda_ms[i] * 1'000'000.0));
    }
  }
  const auto received_ns =
      slot.metadata.capture.source != LiveSource::Screen ? slot.metadata.captured_ns : 0;
  if (auto* sample = performance::AnalysisMeasurement::source(slot.metadata.arrival))
    sample->ready.add(
        {slot.metadata.arrival, slot.metadata.produced_ns, slot.gpu_ready_ns, slot.metadata.frame});
  if (performance_)
    performance_->captured(slot.metadata.produced_ns, received_ns, slot.gpu_ready_ns);
  common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
    log.trace(
        R"({{"event":"live.performance.capture","session":{},"frame":{},"produced_ns":{},"received_ns":{},"gpu_ready_ns":{}}})",
        slot.metadata.frame.session, slot.metadata.frame.sequence, slot.metadata.produced_ns,
        received_ns, slot.gpu_ready_ns);
  });
  if (timing)
    common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
      log.trace(
          R"({{"event":"live.screen.gpu_ready","session":{},"frame":{},"accepted_ns":{},"callback_ns":{},"settling_ns":{},"settled_ns":{},"ready_ns":{},"import_begin":{},"image_begin":{},"image_created":{},"image_bound":{},"imported":{},"drawn":{},"mapped":{},"arrayed":{},"copied":{},"unmapped":{},"restored":{},"joined":{},"recorded":{},"cuda_ms":[{},{},{}],"slot":{},"slot_count":{},"direct_pool":{},"host_upload":{}}})",
          slot.metadata.frame.session, slot.metadata.frame.sequence, slot.screen_accepted_ns,
          slot.gpu_ready_ns, timing->settling, timing->settled, published_ns, timing->import_begin,
          timing->image_begin, timing->image_created, timing->image_bound, timing->imported,
          timing->drawn, timing->mapped, timing->arrayed, timing->copied, timing->unmapped,
          timing->restored, timing->joined, timing->recorded, timing->cuda_ms[0],
          timing->cuda_ms[1], timing->cuda_ms[2], slot.index, slot_count_, timing->direct_pool,
          timing->host_upload);
    });
}

void LiveVideoIngress::settle_failed_submission(CameraTransfers::Credit& credit) noexcept {
  settle_camera_hosts();
  retire_output(credit);
}

void LiveVideoIngress::retire_output(CameraTransfers::Credit& credit) noexcept {
  auto scope = cuda_.scope();
  auto& slot = *credit.output;
  const auto status = scope ? scope.Record(cudaStreamSynchronize(slot.stream)) : scope.status();
  if (status != cudaSuccess && camera_->unconfirmed == cudaSuccess)
    camera_->unconfirmed = status;
  if (!slot_state_is(slot.state, SlotState::Terminal))
    publish_slot(slot, status == cudaSuccess ? SlotState::Free : SlotState::Terminal);
  credit.release_output();
}

DeviceFrameLease LiveVideoIngress::take_latest() {
  const int index = latest_.load(std::memory_order_acquire);
  if (index < 0 || index >= static_cast<int>(slot_count_))
    return {};
  auto& slot = slots_[index];
  if (!transition_slot_state(slot.state, SlotState::Published, SlotState::Acquired))
    return {};
  if (screen_slot_ == &slot)
    screen_slot_ = nullptr;
  slot.published->view =
      slot.metadata.View(slot.index, slot.pixels, slot.pitch_bytes, capacity_,
                         slot.pitch_bytes * capacity_.height, slot.ready, slot.stream);
  auto& view = slot.published->view;
  view.publication = slot.generation;
  view.admission = slot.admission;
  view.admission_owner = slot.published->publication;
  view.visibility_stamp = slot.generation ? &slot.generation->visible : nullptr;
  auto& source = slot.published->source;
  if (source.lease) {
    view.source = &source;
    const auto offset = slot.pixels - source.address;
    const auto total = source.lease.grant().request.key.useful_bytes;
    view.allocation_bytes = source && offset < total ? total - offset : 0;
    view.allocation_extent = view.initialized_extent;
  }
  if (!view.valid()) {
    publish_slot(slot, SlotState::Free);
    publish_failure(
        {capture::StatusCode::kInternalError, "Live frame exceeds its initialized BGR window"});
    return {};
  }
  if (source.lease) {
    /// Ties a checked-out direct frame to its pool read until the last actual reader releases it.
    struct Reader {
      /// Retains the slot's view, stream and ready event across checkout.
      std::shared_ptr<PublishedFrame> frame;
      /// Owns the transferred pool read so returning it need not await another reservation.
      gpu::DmaImageRead read;
    };

    auto reader = gpu::DmaImageRead::Retain<Reader>(slot.published, std::move(source));
    view.source = &reader->read;
    return {std::move(reader), &view};
  }
  return {slot.published, &slot.published->view};
}

void LiveVideoIngress::set_ready_listener(std::function<void()> listener) {
  ready_signal_->set_listener(std::move(listener));
}

void LiveVideoIngress::set_failure_listener(FailureListener listener) {
  if (!listener) {
    failure_listener_.store(nullptr, std::memory_order_release);
    return;
  }
  failure_listener_.store(std::make_shared<const FailureListener>(std::move(listener)),
                          std::memory_order_release);
}

void LiveVideoIngress::publish_failure(capture::Status failure) const noexcept {
  if (failure.ok())
    return;
  const auto listener = failure_listener_.load(std::memory_order_acquire);
  if (listener == nullptr || !*listener)
    return;
  try {
    (*listener)(std::move(failure));
  } catch (...) {
  }
}

bool LiveVideoIngress::running() const noexcept {
  return running_.load(std::memory_order_acquire);
}

void LiveVideoIngress::release_resources() noexcept {
  running_.store(false, std::memory_order_release);
  if (slots_ == nullptr)
    return;
  settle();
  ready_signal_->set_listener({});
  auto scope = cuda_.scope();
  const bool settled =
      scope &&
      std::ranges::none_of(std::span(slots_.get(), slot_count_), [](const DeviceSlot& slot) {
        return slot_state_is(slot.state, SlotState::Terminal);
      });
  const auto completion = scope.completion(settled);
  retirement_.ReleaseOrQuarantine(std::move(slots_), completion);
  if (completion == cudaSuccess)
    latest_.store(-1, std::memory_order_release);
}
}  // namespace mmltk::backend::media::live
