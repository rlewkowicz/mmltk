#include "live_raw_frame_cache.h"
#include "timing/live_measurement.h"
#include "backend/media/video/video_frame_convert.h"
#include "frameworks/gpu/cuda/cuda_high_water_allocation.h"
#include "frameworks/gpu/memory/pinned_host_buffer.h"
#include "frameworks/gpu/memory/device_dma_pool.h"
#include <algorithm>
#include <mutex>
#include <utility>
#include <spdlog/spdlog.h>
import mmltk.common.logging.mmltk_logging;

namespace mmltk::backend::media::live {
/// Keeps all resources of the single asynchronous raw frame read together.
struct LiveRawFrameCache::Readback {
  /// Retains source pixels independently of history rotation until transfer completion.
  DeviceFrameLease input;
  /// Counts packed three-channel bytes requested for this read.
  std::size_t bytes{};
  /// Measures reusable device conversion capacity in bytes.
  std::size_t capacity{};
  /// Provides temporary device storage when RGB input requires channel conversion.
  gpu::CudaHighWaterAllocation<void*> output;
  /// Orders source readiness, optional conversion, host copy and completion notification.
  cudaStream_t stream{};
  /// Retains the packed host result until reuse or cache destruction.
  std::unique_ptr<gpu::PinnedHostBuffer> pinned = gpu::PinnedHostBuffer::ForCurrentDevice();
  /// Publishes stream completion for nonblocking result collection.
  std::atomic_bool complete{};
  /// Protects listener invocation from concurrent detachment during shutdown.
  std::mutex mutex;
  /// Wakes the resource worker when copied bytes become available.
  std::function<void()> ready;
};

LiveRawFrameCache::LiveRawFrameCache(std::uint32_t history, LivePhysicalCudaContext cuda,
                                     std::function<void()> ready)
    : cuda_(std::move(cuda)), history_(history), listener_(std::move(ready)) {
}

LiveRawFrameCache::~LiveRawFrameCache() {
  if (!readback_)
    return;
  auto& read = *readback_;
  {
    std::lock_guard lock(read.mutex);
    read.ready = {};
  }
  auto scope = cuda_.scope();
  if (scope)
    synchronize_live_cuda_stream(scope, read.stream);
  if (scope) {
    static_cast<void>(scope.Record(read.output.ReleaseAll(cudaFree).failure));
    static_cast<void>(scope.Record(static_cast<cudaError_t>(read.pinned->ReleaseSettled())));
    destroy_live_cuda_stream(scope, read.stream);
  }
  if (!scope)
    std::move(retirement_->lease)
        .Install(gpu::TerminalCudaCustody::Share(std::move(readback_)), scope.status());
}

void LiveRawFrameCache::store(DeviceFrameLease input) {
  if (history_.empty())
    return;
  history_[next_] = std::move(input);
  next_ = (next_ + 1) % history_.size();
}

DeviceFrameLease LiveRawFrameCache::retain(DeviceFrameLease frame) {
  if (!frame || !frame->source || frame->source->lease.independently_charged())
    return frame;
  const auto& source = *frame->source;
  auto read = source.owner->Acquire(source.lease.grant().ticket);
  if (!read) {
    common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
      const auto& grant = source.lease.grant();
      log.trace(
          R"({{"event":"live.source.retain_refused","session":{},"frame":{},"source_ordinal":{},"slot":{},"generation":{},"clean_generation":{},"pool_available":{},"independently_charged":{},"available_callbacks":{}}})",
          frame->frame.session, frame->frame.sequence, frame->arrival.ordinal, grant.ticket.slot,
          grant.ticket.generation, grant.clean.generation, source.owner->available(),
          source.lease.independently_charged(), source.owner->available_callbacks());
    });
    return {};
  }

  /// Couples an independently charged pool read to its original frame metadata.
  struct Reader {
    /// Retains the original checkout while the independent frame view survives.
    DeviceFrameLease origin;
    /// Owns a separate read of the exact pool ticket.
    gpu::DmaImageRead source;
    /// Rebinds the copied frame to the independently retained source.
    DeviceFrameView view;
  };

  auto reader = gpu::DmaImageRead::Retain<Reader>(
      frame, gpu::DmaImageRead{source.owner, std::move(read), source.address}, *frame);
  reader->view.source = &reader->source;
  const auto* view = &reader->view;
  return {std::move(reader), view};
}

void LiveRawFrameCache::clear() noexcept {
  std::ranges::fill(history_, DeviceFrameLease{});
}

bool LiveRawFrameCache::begin_raw_readback(LiveRawFrameReadbackWork work) {
  if (!work.valid() || (readback_ && readback_->input))
    return false;
  if (!work.input) {
    auto found = std::ranges::find_if(
        history_, [&](const auto& input) { return input && input->frame == work.frame; });
    if (found == history_.end())
      return false;
    work.input = retain(*found);
    if (!work.input)
      return false;
  }
  const auto& input = *work.input;
  const std::size_t pitch = std::size_t(input.width) * 3;
  const auto bytes = pitch * input.height;
  if (work.destination_bytes < bytes)
    return false;
  auto scope = cuda_.scope();
  if (!scope)
    return false;
  if (!readback_) {
    retirement_.emplace();
    readback_ = std::make_shared<Readback>();
    readback_->ready = listener_;
  }
  auto& read = *readback_;
  if (!scope.TryPrepareSettledPinned(*read.pinned, bytes))
    return false;
  if (!read.stream &&
      scope.Record(cudaStreamCreateWithFlags(&read.stream, cudaStreamNonBlocking)) != cudaSuccess)
    return false;
  const bool convert = input.clean_order == gpu::SourceChannels::Rgb;
  if (convert && bytes > read.capacity &&
      scope.RecordReplacement(read.output.ReplaceDeviceBytes(read.capacity, bytes)) != cudaSuccess)
    return false;
  read.input = std::move(work.input);
  read.bytes = bytes;
  auto status = scope.Record(cudaStreamWaitEvent(read.stream, input.ready, 0));
  const auto* pixels = reinterpret_cast<const std::uint8_t*>(input.pixels);
  if (status == cudaSuccess && convert) {
    video::VideoColorConversion conversion;
    conversion.rgb = true;
    conversion.chroma_x = conversion.chroma_y = 0;
    for (int channel = 0; channel < 3; ++channel)
      conversion.planes[channel] = {pixels, input.pitch_bytes, 3, channel};
    auto* destination = static_cast<std::uint8_t*>(read.output.active());
    status = scope.Record(video::convert_video_packed(conversion, input.width, input.height,
                                                      destination, pitch, read.stream));
    if (status == cudaSuccess) {
      pixels = destination;
      if (auto* window = performance::LiveMeasurement::active())
        window->copies[performance::CopyMetric::clean_conversion].add(pitch, input.height);
    }
  }
  if (status == cudaSuccess)
    status = scope.Record(cudaMemcpy2DAsync(read.pinned->data(), pitch, pixels,
                                            convert ? pitch : input.pitch_bytes, pitch,
                                            input.height, cudaMemcpyDeviceToHost, read.stream));
  if (status == cudaSuccess) {
    if (auto* window = performance::LiveMeasurement::active())
      window->copies[performance::CopyMetric::output_readback].add(pitch, input.height);
    status = scope.Record(cudaLaunchHostFunc(read.stream, ReadbackComplete, &read));
  }
  if (status == cudaSuccess)
    return true;
  if (scope.Record(cudaStreamSynchronize(read.stream)) == cudaSuccess)
    read.input.reset();
  return false;
}

void CUDART_CB LiveRawFrameCache::ReadbackComplete(void* context) noexcept {
  auto& read = *static_cast<Readback*>(context);
  read.complete.store(true, std::memory_order_release);
  std::lock_guard lock(read.mutex);
  if (read.ready)
    read.ready();
}

std::optional<LiveRawFrameReadbackResult> LiveRawFrameCache::finish(bool success) noexcept {
  if (!readback_ || !readback_->input)
    return {};
  auto& read = *readback_;
  auto frame = read.input->frame;
  if (success)
    read.input.reset();
  return LiveRawFrameReadbackResult{
    frame, success ? static_cast<const std::uint8_t*>(read.pinned->data()) : nullptr,
    success ? read.bytes : 0, success};
}

std::optional<LiveRawFrameReadbackResult> LiveRawFrameCache::take_raw_readback_result() noexcept {
  return readback_ && readback_->complete.exchange(false, std::memory_order_acq_rel) ? finish(true)
                                                                                     : std::nullopt;
}

std::optional<LiveRawFrameReadbackResult> LiveRawFrameCache::settle_raw_readback() noexcept {
  if (!readback_ || !readback_->input)
    return {};
  auto& read = *readback_;
  auto scope = cuda_.scope();
  const bool completed = scope && scope.Record(cudaStreamSynchronize(read.stream)) == cudaSuccess;
  read.complete.store(false, std::memory_order_release);
  return finish(completed);
}
}  // namespace mmltk::backend::media::live
