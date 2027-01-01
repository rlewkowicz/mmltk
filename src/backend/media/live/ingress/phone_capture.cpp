#include "phone_capture.h"
#include "backend/media/codec_resources.h"
#include "backend/media/video/video_cuda.h"
#include "backend/media/video/video_frame_convert.h"
#include "gpu/live_device_types.h"
#include "live_session_controller.h"
#include "common/system/execution_policy.h"
#include "common/system/time_utils.h"
#include <atomic>
#include <thread>
#include <cuda.h>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext_cuda.h>
}
#include <algorithm>
#include <array>
#include <cstring>
#include <stdexcept>
#include <utility>

namespace mmltk::backend::media::live {
namespace {
/// Limits one compressed phone access unit to two mebibytes before decoder padding.
constexpr int packet_limit = 2 * 1024 * 1024;
}  // namespace

/// Owns the low-delay hardware decoder and single-producer, single-consumer picture mailbox.
struct PhoneCapture::Decoder {
  /// Retains the H.264 decoder configured for CUDA output.
  media::codec::Context codec;
  /// Owns reusable padded packet bytes, replacing storage when the codec retains a reference.
  media::codec::Packet packet{av_packet_alloc()};

  /// Couples one decoder frame to the CUDA event signaling its completion.
  struct Surface {
    /// Shares the decoded surface until the last conversion or mailbox reader releases it.
    std::shared_ptr<AVFrame> frame;
    /// Signals the decoder stream's completion for this specific surface.
    cudaEvent_t decoded{};
  };

  /// Reserves three mailbox and decoder surfaces plus one for each permitted asynchronous
  /// conversion.
  std::array<Surface, kPhoneConversions + 3> surfaces{};
  /// Orders hardware decode work and per-picture readiness events.
  cudaStream_t stream{};

  /// Transfers one decoded picture or connection boundary and its associated counters. A single
  /// producer and consumer each hold a private envelope and exchange only the middle index.
  struct Envelope {
    /// Holds the decoder surface or an empty picture for a disconnect.
    PhonePicture picture;
    /// Identifies the connection boundary even when a newer frame replaces the disconnect
    /// notification.
    std::uint64_t epoch{};
    /// Combines reported transport drops and displaced mailbox entries.
    std::uint64_t drops{};
    /// Carries the announced source frame rate in frames per second.
    unsigned fps{};
  };

  /// Separates producer, consumer and exchange storage so neither side waits for picture access.
  std::array<Envelope, 3> slots{};
  /// Marks an unread envelope in the atomic middle index.
  static constexpr unsigned fresh = 4;
  /// Indexes the decoder's exclusively writable envelope.
  unsigned writing = 1;
  /// Indexes the envelope held by the ingestion consumer.
  unsigned reading = 0;
  /// Exchanges envelope ownership atomically with an unread marker.
  std::atomic_uint middle{2};
  /// Wakes the decoder on receiver data or a stop request.
  std::atomic_bool input{};
  /// Publishes an uncaught decoding failure to ingestion.
  std::atomic_bool failed{};
  /// Preserves the worker exception for rethrow on the next consumer drain.
  std::exception_ptr failure;
  /// Owns the cancellable decode loop and its device binding.
  std::jthread worker;

  /// Signal the decoder's atomic input wait without queuing redundant wakeups.
  void notify() noexcept {
    input.store(true, std::memory_order_release);
    input.notify_one();
  }

  /// Counts consecutive decode errors before rejecting the stream on the third.
  unsigned errors{};

  /// Release mailbox references, surfaces and codec state before destroying the decode stream.
  ~Decoder() {
    for (auto& slot : slots)
      slot.picture.surface.reset();
    for (auto& surface : surfaces) {
      surface.frame.reset();
      if (surface.decoded)
        cudaEventDestroy(surface.decoded);
    }
    packet.reset();
    codec.reset();
    if (stream)
      cudaStreamDestroy(stream);
  }

  /// Require CUDA H.264 decoding on the selected device with oriented dimensions bounded by 3840 by
  /// 2160 or the transpose.
  void initialize(int device) {
    for (auto& [frame, decoded] : surfaces) {
      frame = media::codec::Frame{av_frame_alloc()};
      if (!frame || cudaEventCreateWithFlags(&decoded, cudaEventDisableTiming) != cudaSuccess)
        throw std::bad_alloc();
    }
    const auto* decoder = avcodec_find_decoder(AV_CODEC_ID_H264);
    if (!decoder)
      throw std::runtime_error("Phone requires FFmpeg H.264 decoding");
    codec.reset(avcodec_alloc_context3(decoder));
    if (!codec || !packet || av_new_packet(packet.get(), packet_limit) < 0)
      throw std::bad_alloc();
    codec->thread_count = 1;
    codec->extra_hw_frames = static_cast<int>(surfaces.size());
    codec->flags |= AV_CODEC_FLAG_LOW_DELAY;
    codec->max_pixels = 4096 * 2304;
    codec->get_format = [](AVCodecContext* ctx, const AVPixelFormat* formats) {
      if (ctx->width <= 0 || ctx->height <= 0 || std::max(ctx->width, ctx->height) > 3840 ||
          std::min(ctx->width, ctx->height) > 2160)
        return AV_PIX_FMT_NONE;
      for (; *formats != AV_PIX_FMT_NONE; ++formats)
        if (*formats == AV_PIX_FMT_CUDA)
          return AV_PIX_FMT_CUDA;
      return AV_PIX_FMT_NONE;
    };
    if (video::attach_cuda_device(*codec, device) < 0 ||
        cudaStreamCreateWithFlags(&stream, cudaStreamNonBlocking) != cudaSuccess)
      throw std::runtime_error("Could not create the phone decode stream");
    auto* hw = reinterpret_cast<AVHWDeviceContext*>(codec->hw_device_ctx->data);
    static_cast<AVCUDADeviceContext*>(hw->hwctx)->stream = reinterpret_cast<CUstream>(stream);
    if (avcodec_open2(codec.get(), decoder, nullptr) < 0)
      throw std::runtime_error("Could not open NVIDIA video decoding on the selected Live GPU");
  }
};

PhoneCapture::PhoneCapture(const LiveDataPlaneConfig& config, LivePhysicalCudaContext cuda,
                           Wake wake, std::uintptr_t context,
                           capture::SourceArrivalListener listener)
    : decoder_(std::make_unique<Decoder>()),
      capacity_(config.output_capacity),
      arrived_(std::move(listener)),
      wake_(wake),
      context_(context) {
  set_rate_cap(config.capture.rate_cap);
  decoder_->initialize(cuda.device());
  char result[kPhoneMessageCapacity]{}, fingerprint[kPhoneFingerprintCapacity]{};
  std::unique_ptr<void, decltype(&mmltk_phone_close)> receiver(
      mmltk_phone_open(
          [](std::uintptr_t token) noexcept { reinterpret_cast<Decoder*>(token)->notify(); },
          reinterpret_cast<std::uintptr_t>(decoder_.get()), result, fingerprint),
      mmltk_phone_close);
  if (!receiver)
    throw std::runtime_error(std::string("Phone endpoint: ") + result);
  pairing_ = result;
  fingerprint_ = fingerprint;
  server_ = receiver.get();
  decoder_->worker =
      std::jthread([this, &config, cuda](std::stop_token stop) { decode(config, cuda, stop); });
  static_cast<void>(receiver.release());
}

PhoneCapture::~PhoneCapture() {
  close();
}

void PhoneCapture::close() noexcept {
  if (decoder_->worker.joinable()) {
    decoder_->worker.request_stop();
    decoder_->notify();
    decoder_->worker.join();
  }
  if (server_)
    mmltk_phone_close(std::exchange(server_, nullptr));
}

void PhoneCapture::set_rate_cap(capture::SourceRate cap) {
  cap_ = cap;
  limit_.configure(cap_, cadence_.negotiated);
}

void PhoneCapture::request_view(const LiveFrameGeometry& geometry) {
  PhoneView view{};
  if (!geometry.preview && (geometry.sampled.width != geometry.source_extent.width ||
                            geometry.sampled.height != geometry.source_extent.height))
    view = {geometry.source_extent, geometry.sampled};
  if (requested_ == view)
    return;
  requested_ = view;
  mmltk_phone_view(server_, &view);
}

void PhoneCapture::decode(const LiveDataPlaneConfig& config, LivePhysicalCudaContext cuda,
                          std::stop_token stop) {
  auto& d = *decoder_;
  try {
    const auto& placement = config.capture.execution->placement;
    common::system::ScopedExecutionPolicy policy(
        {placement.cpus, "phone-decode", 1, placement.numa_node, -10, false});
    gpu::ResourceOwnerCommandAuthority commands(config.resource_worker);
    auto primary = commands.binding().EnterMandatedOwnerThread();
    auto delegated = cuda.delegate(commands.binding());
    auto scope = cuda.scope();
    if (!primary || !delegated || !scope ||
        scope.Record(config.device_api.set(config.device_api.context, cuda.device())) !=
            cudaSuccess)
      throw std::runtime_error("Cannot enter the phone decode context");
    std::uint64_t epoch = 0, replaced = 0;
    while (!stop.stop_requested()) {
      d.input.wait(false, std::memory_order_acquire);
      d.input.store(false, std::memory_order_release);
      while (!stop.stop_requested()) {
        PhoneInfo info;
        const int n = mmltk_phone_read(server_, d.packet->data, packet_limit, &info);
        if (!n)
          break;
        if (n < -1)
          throw std::runtime_error("Phone HTTPS listener failed");
        auto& slot = d.slots[d.writing];
        slot.picture.surface.reset();
        if (n == -1) {
          ++epoch;
          d.errors = 0;
          avcodec_flush_buffers(d.codec.get());
        } else if (!decode_one(slot.picture, info, n)) {
          continue;
        }
        slot.epoch = epoch;
        slot.fps = info.fps;
        slot.drops = info.drops + replaced;
        const auto prior = d.middle.exchange(d.writing | Decoder::fresh, std::memory_order_acq_rel);
        d.writing = prior & ~Decoder::fresh;
        if (prior & Decoder::fresh)
          ++replaced;
        else
          wake_(context_);
      }
    }
  } catch (...) {
    d.failure = std::current_exception();
    d.failed.store(true, std::memory_order_release);
    wake_(context_);
  }
}

PhoneCapture::Result PhoneCapture::next() {
  auto& d = *decoder_;
  if (d.failed.load(std::memory_order_acquire))
    std::rethrow_exception(d.failure);
  const bool fresh = d.middle.load(std::memory_order_acquire) & Decoder::fresh;
  if (!fresh && !replay_)
    return Result::Idle;
  replay_ = false;
  picture_.surface.reset();
  // A reconnect can replace a disconnect before Live runs. Observe the
  // boundary first, then consume the latest picture on the next drain.
  if (fresh)
    d.reading = d.middle.exchange(d.reading, std::memory_order_acq_rel) & ~Decoder::fresh;
  auto& slot = d.slots[d.reading];
  if (slot.epoch != epoch_) {
    epoch_ = slot.epoch;
    cadence_ = {};
    limit_.configure(cap_, {});
    requested_ = {};
    picture_ = {};
    if (slot.picture.surface) {
      replay_ = true;
      wake_(context_);
    }
    return Result::Disconnected;
  }
  if (!slot.picture.surface)
    return Result::Idle;
  picture_ = std::move(slot.picture);
  drops_ = slot.drops;
  arrived_(picture_.arrival);
  const auto rate = capture::SourceRate::from(slot.fps, 1);
  if (rate != cadence_.source) {
    cadence_.source = cadence_.negotiated = rate;
    limit_.configure(cap_, rate);
  }
  return limit_.admit() ? Result::Frame : Result::Idle;
}

bool PhoneCapture::decode_one(PhonePicture& picture, PhoneInfo& info, int n) {
  auto& decoder = *decoder_;
  auto* packet = decoder.packet.get();
  const auto now = common::system::steady_clock_now_ns();
  const auto received = now - std::min(now, info.age_ns);
  packet->size = n;
  std::memset(packet->data + n, 0, AV_INPUT_BUFFER_PADDING_SIZE);
  if (info.restart)
    avcodec_flush_buffers(decoder.codec.get());
  // WebRTC H.264 carries one picture per access unit without B-frame delay.
  auto free = std::ranges::find_if(
      decoder.surfaces, [](const auto& surface) { return surface.frame.use_count() == 1; });
  if (free == decoder.surfaces.end())
    throw std::logic_error("All phone decoder surfaces are in use");
  auto* frame = free->frame.get();
  av_frame_unref(frame);
  int status = avcodec_send_packet(decoder.codec.get(), packet);
  if (status >= 0)
    status = avcodec_receive_frame(decoder.codec.get(), frame);
  if (av_buffer_get_ref_count(packet->buf) > 1) {
    // A codec retaining this packet must never observe the next network write.
    av_packet_unref(packet);
    if (av_new_packet(packet, packet_limit) < 0)
      throw std::bad_alloc();
  }
  if (status == AVERROR(EAGAIN))
    return false;
  if (status < 0 || frame->decode_error_flags || (frame->flags & AV_FRAME_FLAG_CORRUPT)) {
    if (++decoder.errors >= 3)
      throw std::runtime_error(
          "Cannot decode phone H.264 with NVDEC. Try a lower resolution or check GPU video "
          "support.");
    mmltk_phone_resync(server_);
    return false;
  }
  decoder.errors = 0;
  auto* hw = frame->hw_frames_ctx ? reinterpret_cast<AVHWFramesContext*>(frame->hw_frames_ctx->data)
                                  : nullptr;
  if (!hw || hw->sw_format != AV_PIX_FMT_NV12 || frame->format != AV_PIX_FMT_CUDA ||
      !frame->data[0] || !frame->data[1] || frame->width <= 0 || frame->height <= 0 ||
      frame->linesize[0] < frame->width || frame->linesize[1] < frame->width)
    throw std::runtime_error("Phone requires an 8-bit NVDEC video surface");
  picture.arrival = {identity_.session, ++ordinal_, received, received};
  auto* device = static_cast<AVCUDADeviceContext*>(hw->device_ctx->hwctx);
  if (cudaEventRecord(free->decoded, reinterpret_cast<cudaStream_t>(device->stream)) != cudaSuccess)
    throw std::runtime_error("Failed to record phone decode completion");
  picture.ready = free->decoded;
  picture.surface = free->frame;
  picture.encoded = {static_cast<unsigned>(frame->width), static_cast<unsigned>(frame->height)};
  if (info.rotation % 2)
    std::swap(picture.encoded.width, picture.encoded.height);
  // WebRTC can downscale under congestion. Keep Live's coordinate space
  // fixed across rate adaptation and when only a crop is on the wire.
  auto source = info.view.source.valid() ? info.view.source : picture.encoded;
  picture.transmitted = info.view.crop;
  if (!picture.transmitted.valid() &&
      (source.width < source.height) != (picture.encoded.width < picture.encoded.height))
    std::swap(source.width, source.height);
  picture.extent = source.scaled_to_fit(capacity_);
  auto& color = picture.color;
  color = {};
  color.clockwise_quarters = info.rotation;
  color.assign_nv12(frame->data[0], static_cast<std::size_t>(frame->linesize[0]), frame->data[1],
                    static_cast<std::size_t>(frame->linesize[1]));
  video::apply_frame_color(color, *frame, video::VideoColorSource::Phone);
  return true;
}

cudaError_t PhonePicture::convert(VisualRegion crop, std::uint8_t* destination, std::size_t pitch,
                                  cudaStream_t stream,
                                  frameworks::gpu::SourceChannels order) const {
  if (!crop.fits_within(extent) || !surface)
    return cudaErrorInvalidValue;
  auto input = color;
  input.order = order;
  auto width = crop.width, height = crop.height;
  // Inverse-map from Live source space to the transmitted NV12 planes.
  const auto bounds =
      transmitted.valid() ? transmitted : VisualRegion{0, 0, extent.width, extent.height};
  if (transmitted.valid() && crop != bounds)
    return cudaErrorInvalidValue;
  crop.x -= bounds.x;
  crop.y -= bounds.y;
  const auto x = crop.x * encoded.width / bounds.width, y = crop.y * encoded.height / bounds.height;
  const auto right = std::max(x + 1U, (crop.x + width) * encoded.width / bounds.width);
  const auto bottom = std::max(y + 1U, (crop.y + height) * encoded.height / bounds.height);
  input.source_x = x;
  input.source_y = y;
  input.source_width = right - x;
  input.source_height = bottom - y;
  if (input.clockwise_quarters == 1 || input.clockwise_quarters == 2)
    input.source_x = encoded.width - right;
  if (input.clockwise_quarters == 2 || input.clockwise_quarters == 3)
    input.source_y = encoded.height - bottom;
  if (input.clockwise_quarters % 2) {
    std::swap(input.source_x, input.source_y);
    std::swap(input.source_width, input.source_height);
    std::swap(width, height);
  }
  if (input.source_width == width && input.source_height == height)
    input.source_width = input.source_height = 0;
  const auto status = cudaStreamWaitEvent(stream, ready, 0);
  return status == cudaSuccess ? static_cast<cudaError_t>(video::convert_video_packed(
                                     input, width, height, destination, pitch, stream))
                               : status;
}
}  // namespace mmltk::backend::media::live
