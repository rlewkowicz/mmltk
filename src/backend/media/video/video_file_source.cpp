#include "video_file_source.h"
#include "backend/media/codec_resources.h"
#include "video_frame_convert.h"
#include "video_cuda.h"
#include "video_media_detail.h"
#include "common/system/numa_memory.h"
#include "frameworks/gpu/cuda/cuda_context_scope.h"
#include "frameworks/gpu/memory/pinned_host_buffer.h"
#include "frameworks/gpu/cuda/cuda_high_water_allocation.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include <cuda_runtime_api.h>
#include <cuda.h>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_cuda.h>
#include <libavutil/pixdesc.h>
#include <libavutil/imgutils.h>
#include <libavutil/log.h>
#include <libavutil/opt.h>
#include <libavutil/display.h>
#include <libswscale/swscale.h>
}
#include <cmath>
#include <algorithm>
#include <array>
#include <cstdarg>
#include <cerrno>
#include <cstdio>
#include <memory>
#include <mutex>
#include <utility>
#include <spdlog/spdlog.h>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>
import mmltk.common.logging.mmltk_logging;

namespace mmltk::backend::media::video {
namespace {
/// Route enabled FFmpeg diagnostics through the video logger at the corresponding severity.
void video_log(void*, int level, const char* format, va_list arguments) {
  // FFmpeg's optional AV_LOG_C decoration is outside its low severity byte.
  const auto message_level = level >= 0 ? level & 0xff : level;
  // av_vlog dispatches custom callbacks regardless of av_log_level.
  if (message_level > av_log_get_level())
    return;
  const auto severity = message_level <= AV_LOG_FATAL     ? spdlog::level::critical
                        : message_level <= AV_LOG_ERROR   ? spdlog::level::err
                        : message_level <= AV_LOG_WARNING ? spdlog::level::warn
                        : message_level <= AV_LOG_INFO    ? spdlog::level::info
                        : message_level <= AV_LOG_DEBUG   ? spdlog::level::debug
                                                          : spdlog::level::trace;
  try {
    mmltk::common::logging::log_if_enabled("video", severity, [&](auto& logger) {
      char text[2048]{};
      va_list copy;
      va_copy(copy, arguments);
      std::vsnprintf(text, sizeof(text), format, copy);
      va_end(copy);
      logger.log(severity, "{}", text);
    });
  } catch (...) {
  }
}

/// Throw the CUDA runtime diagnostic for any unsuccessful operation.
void cuda_check(cudaError_t result) {
  if (result != cudaSuccess)
    throw std::runtime_error(cudaGetErrorString(result));
}
}  // namespace

void VideoFileSource::ConfigureLogging(LogCallback callback) {
  const auto selected = mmltk::common::logging::level();
  int admission = AV_LOG_QUIET;
  switch (selected) {
    case spdlog::level::trace:
      admission = AV_LOG_TRACE;
      break;
    case spdlog::level::debug:
      admission = AV_LOG_DEBUG;
      break;
    case spdlog::level::info:
      admission = AV_LOG_INFO;
      break;
    case spdlog::level::warn:
      admission = AV_LOG_WARNING;
      break;
    case spdlog::level::err:
      admission = AV_LOG_ERROR;
      break;
    case spdlog::level::critical:
      admission = AV_LOG_FATAL;
      break;
    default:
      break;
  }
  av_log_set_level(admission);
  av_log_set_callback(admission == AV_LOG_QUIET ? nullptr : callback ? callback : &video_log);
}

VideoFileSource::StorageLimits::StorageLimits(VideoFrameCapacity requested)
    : maximum_pixels(requested.maximum_pixels) {
  constexpr auto maximum = std::numeric_limits<std::size_t>::max();
  if (maximum_pixels == 0U || maximum_pixels > maximum / (3U * sizeof(float)) ||
      maximum_pixels > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
    throw std::invalid_argument("video frame capacity exceeds supported storage");
  chw_bytes = maximum_pixels * 3U * sizeof(float);
  rgb_bytes = maximum_pixels * 3U;
  const auto page = mmltk::common::system::host_page_size();
  if (rgb_bytes > maximum - (page - 1U))
    throw std::invalid_argument("video frame capacity exceeds page-rounded storage");
  pinned_bytes = mmltk::common::system::page_rounded_bytes(rgb_bytes);
  // Each high-water owner permits at most an incumbent and one replacement.
  // Device RGB uses the page-rounded extent of its pinned transfer allocation.
  if (pinned_bytes > maximum / 4U || chw_bytes > (maximum - 4U * pinned_bytes) / 2U)
    throw std::invalid_argument("video frame capacity exceeds replacement storage");
  owned_bytes = 2U * chw_bytes + 4U * pinned_bytes;
}

std::size_t VideoFileSource::StorageLimits::Pixels(int width, int height) const {
  if (width <= 0 || height <= 0 || width > std::numeric_limits<int>::max() / 3 ||
      static_cast<std::size_t>(width) > maximum_pixels / static_cast<std::size_t>(height))
    throw std::invalid_argument("video frame dimensions exceed supported capacity");
  return static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
}

void VideoFileSource::StorageLimits::Declared(int width, int height) const {
  // Zero means not yet discovered. Known axes still impose a lower bound.
  static_cast<void>(Pixels(width == 0 ? 1 : width, height == 0 ? 1 : height));
}

std::int64_t VideoFileSource::StorageLimits::DecoderPixels(int stride_alignment) const {
  if (stride_alignment <= 0)
    throw std::invalid_argument("video decoder stride alignment is invalid");
  // FFmpeg checks its SIMD-aligned row width against max_pixels. A logical
  // one-pixel row is the worst case; this is an admission ceiling, not an
  // allocation. get_format/get_buffer2 independently enforce logical pixels.
  const auto maximum = std::numeric_limits<std::int64_t>::max();
  return maximum_pixels > static_cast<std::size_t>(maximum / stride_alignment)
             ? maximum
             : static_cast<std::int64_t>(maximum_pixels) * stride_alignment;
}

/// Holds decoder state, reusable media buffers and GPU read dependencies for one source.
struct VideoFileSource::State final {
  /// Derive checked storage limits from the requested pixel capacity before opening input.
  explicit State(VideoFrameCapacity requested_capacity) : limits(requested_capacity) {}

  /// Immutable bounds used during stream discovery, decoding and conversion.
  const StorageLimits limits;
  /// Open local demuxer context supplying stream declarations and packets.
  AVFormatContext* format = nullptr;
  /// Selected decoder context retained until release or software fallback.
  media::codec::Context codec;
  /// Reusable decoded frame held through the GPU’s last source read.
  media::codec::Frame frame{av_frame_alloc()};
  /// Reusable packet storage for video submission and audio forwarding.
  media::codec::Packet packet{av_packet_alloc()};
  /// Cached software converter for producing packed RGB from decoded frames.
  SwsContext* scaler = nullptr;
  /// Pinned host staging retained until the asynchronous RGB upload settles.
  std::unique_ptr<mmltk::frameworks::gpu::PinnedHostBuffer> pinned;
  /// Cancellation token observed during input discovery and packet processing.
  std::stop_token stop;
  /// Borrowed CUDA stream ordering conversion and downstream image consumers.
  cudaStream_t stream = nullptr;
  /// CUDA context captured at source creation for subsequent work and teardown.
  CUcontext context = nullptr;
  /// Event connecting the decoder’s CUDA stream to the conversion stream.
  cudaEvent_t decoder_ready = nullptr;
  /// Event recorded after conversion to protect the decoder frame and upload staging.
  cudaEvent_t source_read = nullptr;
  /// Requires completion of the recorded source read before frame reuse.
  bool source_read_pending = false;
  /// Growable device staging for packed RGB from the software decoder.
  mmltk::frameworks::gpu::CudaHighWaterAllocation<std::uint8_t*> rgb;
  /// Reusable device allocation of three normalized floating-point image planes.
  mmltk::frameworks::gpu::CudaHighWaterAllocation<float*> chw;
  /// Number of pixels accommodated by the current planar device allocation.
  std::size_t capacity = 0U;
  /// Allocated byte capacity of packed RGB device staging.
  std::size_t rgb_capacity = 0U;
  /// Selected video track index, negative before successful stream selection.
  int video_stream = -1;
  /// Reported frame frequency in frames per second, zero while unknown.
  double fps = 0.0;
  /// Declared frame count, zero when the container does not provide one.
  std::uint64_t total = 0U;
  /// Zero-based index assigned to the next successfully converted frame.
  std::uint64_t index = 0U;
  /// Marks submission of the end-of-input packet to the decoder.
  bool draining = false;
  /// Indicates a CUDA device was attached for the current decoding attempt.
  bool hardware_attempt = false;
  /// Marks metadata available after successful decoder admission unless cancellation or terminal
  /// retention intervenes.
  bool admitted = false;
  /// Blocks further decoding after an error escapes source work entered in the captured context.
  bool failed = false;
  /// Local regular file reopened when the initial hardware attempt can fall back.
  std::filesystem::path path;
  /// Optional synchronous consumer receiving retained audio packets during demux.
  std::function<void(const VideoAudioPacket&)> audio;
  /// Per-track audio packet ordinals reset on each open attempt.
  std::vector<std::uint64_t> audio_read;
  /// Per-track delivery history preserved across fallback to avoid replaying audio.
  std::vector<std::uint64_t> audio_delivered;
  /// CUDA ordinal used when attaching a hardware decoder.
  int device_id = 0;
  /// Reopen local input, validate bounded stream declarations and initialize the requested decoder
  /// path.
  void Open(bool hardware);

  /// Permit software fallback only during a hardware attempt before the first frame is returned.
  [[nodiscard]] bool CanRetrySoftware() const noexcept { return hardware_attempt && index == 0U; }

  /// Wait for pending GPU source reads before releasing references on the reusable frame.
  void ReuseFrame() {
    // Decoder surfaces and pinned upload memory must settle before reuse.
    // CHW consumers and its next write remain ordered on the supplied stream.
    if (source_read_pending)
      cuda_check(cudaEventSynchronize(source_read));
    source_read_pending = false;
    av_frame_unref(frame.get());
  }

  /// Resolve display orientation in clockwise quarter turns, preferring frame metadata and
  /// rejecting reflection or arbitrary angles.
  unsigned Rotation() const {
    const auto* parameters = format->streams[video_stream]->codecpar;
    const auto* stream_side = av_packet_side_data_get(
        parameters->coded_side_data, parameters->nb_coded_side_data, AV_PKT_DATA_DISPLAYMATRIX);
    std::size_t size = stream_side ? stream_side->size : 0U;
    const auto* matrix = stream_side ? stream_side->data : nullptr;
    if (const auto* side = av_frame_get_side_data(frame.get(), AV_FRAME_DATA_DISPLAYMATRIX)) {
      matrix = side->data;
      size = side->size;
    }
    if (!matrix)
      return 0U;
    if (size < 9U * sizeof(std::int32_t))
      throw std::runtime_error("invalid video display matrix");
    const auto* transform = reinterpret_cast<const std::int32_t*>(matrix);
    const auto determinant = static_cast<double>(transform[0]) * transform[4] -
                             static_cast<double>(transform[1]) * transform[3];
    if (determinant <= 0.0)
      throw std::runtime_error("unsupported reflected video display matrix");
    const auto degrees = -av_display_rotation_get(transform);
    if (!std::isfinite(degrees))
      throw std::runtime_error("invalid video display rotation");
    const auto quarter = std::lround(degrees / 90.0);
    if (std::abs(degrees - static_cast<double>(quarter) * 90.0) > 0.01)
      throw std::runtime_error("unsupported video display rotation");
    return static_cast<unsigned>((quarter % 4 + 4) % 4);
  }

  /// Release the scaler and codec resources and close input in the owning context.
  void ReleaseDecoder() noexcept {
    sws_freeContext(scaler);
    scaler = nullptr;
    packet.reset();
    frame.reset();
    codec.reset();
    avformat_close_input(&format);
  }

  /// Dispose of the remaining decoder references and demuxer.
  ~State() { ReleaseDecoder(); }

  /// Grow the planar buffer only when needed, settling the stream before replacing storage.
  void Reserve(std::size_t pixels) {
    if (pixels <= capacity)
      return;
    cuda_check(cudaStreamSynchronize(stream));
    cuda_check(chw.RetryPending(cudaFree).failure);
    cuda_check(chw.Replace(
                      capacity, pixels,
                      [](float*& address, std::size_t count) noexcept {
                        return cudaMalloc(reinterpret_cast<void**>(&address),
                                          count * 3U * sizeof(float));
                      },
                      cudaFree)
                   .failure);
  }

  /// Validate CUDA frame ownership and component row sizes before reading pixels.
  void ValidateFrameLayout() const {
    auto pixel_format = static_cast<AVPixelFormat>(frame->format);
    if (pixel_format == AV_PIX_FMT_CUDA) {
      if (!frame->hw_frames_ctx || !frame->hw_frames_ctx->data)
        throw std::runtime_error("CUDA video frame lacks device custody");
      pixel_format =
          reinterpret_cast<const AVHWFramesContext*>(frame->hw_frames_ctx->data)->sw_format;
    }
    int rows[4]{};
    require_media(av_image_fill_linesizes(rows, pixel_format, frame->width),
                  "validate video row extents");
    for (unsigned plane = 0U; plane < 4U; ++plane) {
      const auto stride = static_cast<std::int64_t>(frame->linesize[plane]);
      if (rows[plane] > 0 && (!frame->data[plane] || std::abs(stride) < rows[plane] ||
                              (frame->format == AV_PIX_FMT_CUDA && stride < 0)))
        throw std::invalid_argument("video frame row stride is too small");
    }
  }

  /// Convert and orient the current decoded frame into normalized device RGB, retaining original
  /// timing alongside its index.
  VideoFrame Convert() {
    const auto pixels = limits.Pixels(frame->width, frame->height);
    const auto quarters = Rotation();
    if (quarters % 2 != 0)
      static_cast<void>(limits.Pixels(frame->height, frame->width));
    ValidateFrameLayout();
    if (frame->colorspace == AVCOL_SPC_BT2020_CL || frame->colorspace == AVCOL_SPC_YCGCO ||
        frame->colorspace == AVCOL_SPC_SMPTE2085 ||
        frame->colorspace == AVCOL_SPC_CHROMA_DERIVED_CL || frame->colorspace == AVCOL_SPC_ICTCP)
      throw std::runtime_error("unsupported video color matrix");
    const auto width = static_cast<std::uint32_t>(frame->width);
    const auto height = static_cast<std::uint32_t>(frame->height);
    Reserve(pixels);
    VideoColorConversion conversion;
    conversion.clockwise_quarters = quarters;
    if (frame->format == AV_PIX_FMT_CUDA) {
      const auto* frames = reinterpret_cast<const AVHWFramesContext*>(frame->hw_frames_ctx->data);
      const auto* device = reinterpret_cast<const AVCUDADeviceContext*>(frames->device_ctx->hwctx);
      cuda_check(cudaEventRecord(decoder_ready, reinterpret_cast<cudaStream_t>(device->stream)));
      cuda_check(cudaStreamWaitEvent(stream, decoder_ready, 0U));
      const auto* description = av_pix_fmt_desc_get(frames->sw_format);
      if (!description || description->nb_components < 3 ||
          (description->flags & (AV_PIX_FMT_FLAG_BE | AV_PIX_FMT_FLAG_BITSTREAM)))
        throw std::runtime_error("unsupported CUDA video pixel format");
      for (unsigned channel = 0U; channel < 3U; ++channel) {
        const auto& component = description->comp[channel];
        if (component.depth < 8 || component.depth > 16 || frame->linesize[component.plane] <= 0)
          throw std::runtime_error("unsupported CUDA video component layout");
        conversion.planes[channel] = {frame->data[component.plane],
                                      static_cast<std::size_t>(frame->linesize[component.plane]),
                                      component.step,
                                      component.offset,
                                      component.shift,
                                      component.depth};
      }
      conversion.rgb = (description->flags & AV_PIX_FMT_FLAG_RGB) != 0;
      conversion.chroma_x = conversion.rgb ? 0 : description->log2_chroma_w;
      conversion.chroma_y = conversion.rgb ? 0 : description->log2_chroma_h;
      apply_frame_color(conversion, *frame, VideoColorSource::File);
    } else {
      const auto bytes = pixels * 3U;
      if (!pinned)
        pinned = mmltk::frameworks::gpu::PinnedHostBuffer::ForCurrentDevice();
      if (pinned->capacity_bytes() < bytes)
        pinned->ensure_bytes(bytes);
      if (rgb_capacity < bytes) {
        cuda_check(rgb.RetryPending(cudaFree).failure);
        cuda_check(rgb.Replace(
                          rgb_capacity, pinned->capacity_bytes(),
                          [](std::uint8_t*& address, std::size_t size) noexcept {
                            return cudaMalloc(reinterpret_cast<void**>(&address), size);
                          },
                          cudaFree)
                       .failure);
      }
      scaler = sws_getCachedContext(
          scaler, frame->width, frame->height, static_cast<AVPixelFormat>(frame->format),
          frame->width, frame->height, AV_PIX_FMT_RGB24, SWS_BILINEAR, nullptr, nullptr, nullptr);
      if (!scaler)
        throw std::runtime_error("video color converter unavailable");
      const auto color_space =
          frame->colorspace == AVCOL_SPC_UNSPECIFIED ? SWS_CS_DEFAULT : frame->colorspace;
      const auto* coefficients = sws_getCoefficients(color_space);
      require_media(
          sws_setColorspaceDetails(scaler, coefficients, frame->color_range == AVCOL_RANGE_JPEG,
                                   coefficients, 1, 0, 1 << 16, 1 << 16),
          "video color conversion");
      std::uint8_t* destination[]{static_cast<std::uint8_t*>(pinned->data()), nullptr, nullptr,
                                  nullptr};
      int strides[]{frame->width * 3, 0, 0, 0};
      if (sws_scale(scaler, frame->data, frame->linesize, 0, frame->height, destination, strides) !=
          frame->height)
        throw std::runtime_error("video conversion returned incomplete pixels");
      cuda_check(
          cudaMemcpyAsync(rgb.active(), pinned->data(), bytes, cudaMemcpyHostToDevice, stream));
      conversion.assign_packed<frameworks::gpu::SourceChannels::Rgb>(rgb.active(), width * 3U);
    }
    cuda_check(static_cast<cudaError_t>(
        convert_video_chw(conversion, width, height, chw.active(), stream)));
    cuda_check(cudaEventRecord(source_read, stream));
    source_read_pending = true;
    const auto* track = format->streams[video_stream];
    if ((track->avg_frame_rate.num <= 0 || track->avg_frame_rate.den <= 0) &&
        codec->framerate.num > 0 && codec->framerate.den > 0)
      fps = av_q2d(codec->framerate);
    VideoFrame result{chw.active(),
                      conversion.clockwise_quarters % 2U ? height : width,
                      conversion.clockwise_quarters % 2U ? width : height,
                      index++,
                      {}};
    if (frame->best_effort_timestamp != AV_NOPTS_VALUE) {
      const auto seconds = static_cast<double>(frame->best_effort_timestamp) *
                           av_q2d(format->streams[video_stream]->time_base);
      if (std::isfinite(seconds))
        result.presentation_seconds = seconds;
    }
    result.timing = {frame->best_effort_timestamp == AV_NOPTS_VALUE
                         ? std::nullopt
                         : std::optional{frame->best_effort_timestamp},
                     frame->duration, track->time_base.num, track->time_base.den};
    return result;
  }
};

/// Protects decoder and CUDA state with context selection and reserved terminal retirement.
struct VideoFileSource::Owner final {
  /// Reserve a retirement slot and require valid stream settlement and context operations.
  Owner(VideoFrameCapacity capacity,
        std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner> authority,
        decltype(&cudaStreamSynchronize) settlement, mmltk::frameworks::gpu::CudaContextApi api)
      : retirement(authority
                       ? std::move(authority)
                       : std::make_shared<mmltk::frameworks::gpu::TerminalCudaRetirementOwner>(1U)),
        settle(settlement),
        context_api(api),
        state(std::make_shared<State>(capacity)) {
    if (!settle || !context_api.get || !context_api.set)
      throw std::invalid_argument("video settlement operation is unavailable");
  }

  /// Authority retaining source resources that cannot safely be released.
  std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner> retirement;
  /// Stream synchronization operation used to establish consumer completion during cleanup.
  decltype(&cudaStreamSynchronize) settle;
  /// Operations used to save, select and restore CUDA contexts.
  mmltk::frameworks::gpu::CudaContextApi context_api;
  /// Prevents further context work once unsafe state has entered terminal custody.
  bool terminal = false;

  /// Install the shared physical state in terminal custody at most once.
  void Retain() noexcept {
    if (std::exchange(terminal, true))
      return;
    auto retained = state;
    std::move(lease).Install(
        mmltk::frameworks::gpu::TerminalCudaCustody::Share(std::move(retained)), cudaErrorUnknown);
  }

  /// Execute an operation in the captured source context and retain state if safe restoration
  /// fails.
  template <class Operation>
  decltype(auto) Run(Operation&& operation) {
    if (terminal)
      throw mmltk::frameworks::gpu::CudaContextFailure(true);
    mmltk::frameworks::gpu::CudaContextScope scope(
        {this, [](void* owner) noexcept { static_cast<Owner*>(owner)->Retain(); }}, context_api);
    return scope.Run([&]() -> decltype(auto) {
      scope.Select(state->context);
      return std::forward<Operation>(operation)();
    });
  }

  /// Admission reserved before decoder resources are exposed to CUDA work.
  mmltk::frameworks::gpu::TerminalCudaRetirementLease lease = Reserve();
  /// Shared decoder and storage state kept alive across failed retirement.
  std::shared_ptr<State> state;

  /// Obtain a terminal retirement slot or throw before accepting video work.
  mmltk::frameworks::gpu::TerminalCudaRetirementLease Reserve() {
    auto reserved = retirement->Reserve();
    if (!reserved)
      throw std::runtime_error("video retirement admission failed");
    return std::move(*reserved);
  }

  /// Settle consumers and release allocations in their context, retaining resources if retirement
  /// cannot be proved.
  ~Owner() {
    if (terminal)
      return;
    // Invalid-input construction never acquired GPU state.
    if (!state->context)
      return;
    try {
      Run([&] {
        if (state->stream)
          cuda_check(settle(state->stream));
        cuda_check(state->chw.ReleaseAll([](float* address) noexcept { return cudaFree(address); })
                       .failure);
        cuda_check(
            state->rgb.ReleaseAll([](std::uint8_t* address) noexcept { return cudaFree(address); })
                .failure);
        if (state->decoder_ready) {
          cuda_check(cudaEventDestroy(state->decoder_ready));
          state->decoder_ready = nullptr;
        }
        if (state->source_read) {
          cuda_check(cudaEventDestroy(state->source_read));
          state->source_read = nullptr;
        }
        if (state->pinned && state->pinned->ReleaseSettled() != CUDA_SUCCESS)
          throw std::runtime_error("video pinned release failed");
        state->pinned.reset();
        state->ReleaseDecoder();
      });
    } catch (const mmltk::frameworks::gpu::CudaContextFailure& error) {
      if (error.terminal())
        Retain();
    } catch (...) {
      Retain();
    }
  }
};

VideoFileSource::VideoFileSource(
    const std::filesystem::path& path, VideoFrameCapacity capacity, int device,
    std::uintptr_t stream, std::stop_token stop,
    std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner> retirement,
    decltype(&cudaStreamSynchronize) settle)
    : VideoFileSource(path, capacity, device, stream, stop, std::move(retirement), settle,
                      mmltk::frameworks::gpu::CudaContextApi{}) {
}

VideoFileSource::VideoFileSource(
    const std::filesystem::path& path, VideoFrameCapacity capacity, int device,
    std::uintptr_t stream, std::stop_token stop,
    std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner> retirement,
    decltype(&cudaStreamSynchronize) settle, mmltk::frameworks::gpu::CudaContextApi context_api)
    : owner_(std::make_unique<Owner>(capacity, std::move(retirement), settle, context_api)) {
  auto& state = *owner_->state;
  std::error_code path_error;
  if (!std::filesystem::is_regular_file(path, path_error))
    throw std::invalid_argument("prediction video must be a local regular file");
  if (!stream || !state.frame || !state.packet)
    throw std::runtime_error("video decoder allocation failed");
  state.stop = stop;
  state.stream = reinterpret_cast<cudaStream_t>(stream);
  if (owner_->context_api.get(owner_->context_api.context, &state.context) != CUDA_SUCCESS) {
    owner_->Retain();
    throw mmltk::frameworks::gpu::CudaContextFailure(true);
  }
  if (!state.context)
    throw std::runtime_error("video decoder requires an active CUDA context");
  // Production selects logging at startup. Publish both non-atomic FFmpeg
  // globals once before any source opens a codec; subsequent sources only
  // synchronize with that initialization and never rewrite active state.
  static std::once_flag logging_configured;
  std::call_once(logging_configured, [] { ConfigureLogging(); });
  state.path = path;
  state.device_id = device;
  try {
    owner_->Run([&] { state.Open(true); });
  } catch (const mmltk::frameworks::gpu::CudaContextFailure&) {
    throw;
  } catch (...) {
    if (stop.stop_requested())
      return;
    owner_->Run([&] { state.Open(false); });
  }
  if (stop.stop_requested())
    return;
  owner_->Run([&] {
    cuda_check(cudaEventCreateWithFlags(&state.decoder_ready, cudaEventDisableTiming));
    cuda_check(cudaEventCreateWithFlags(&state.source_read, cudaEventDisableTiming));
  });
}

void VideoFileSource::State::Open(bool hardware) {
  admitted = false;
  if (stop.stop_requested())
    return;
  ReuseFrame();
  av_packet_unref(packet.get());
  codec.reset();
  avformat_close_input(&format);
  draining = false;
  format = avformat_alloc_context();
  if (!format)
    throw std::bad_alloc();
  format->interrupt_callback = {
    [](void* opaque) { return static_cast<State*>(opaque)->stop.stop_requested() ? 1 : 0; }, this};
  AVDictionary* options = nullptr;
  av_dict_set(&options, "protocol_whitelist", "file", 0);
  const auto opened = avformat_open_input(&format, path.c_str(), nullptr, &options);
  av_dict_free(&options);
  if (stop.stop_requested())
    return;
  require_media(opened, "open prediction video");
  const auto log_tracks = [&](const char* phase) {
    mmltk::common::logging::log_if_enabled("video", spdlog::level::debug, [&](auto& logger) {
      for (unsigned stream_index = 0; stream_index < format->nb_streams; ++stream_index) {
        const auto* track = format->streams[stream_index];
        const auto* parameters = track->codecpar;
        const auto* matrix = av_packet_side_data_get(
            parameters->coded_side_data, parameters->nb_coded_side_data, AV_PKT_DATA_DISPLAYMATRIX);
        const bool has_matrix = matrix && matrix->size == 9U * sizeof(std::int32_t);
        logger.debug(
            "video source phase={} hardware={} stream={} codec={} width={} height={} frames={} "
            "extradata={} format={} side_data={} display_matrix={} rotation={}",
            phase, hardware, stream_index, avcodec_get_name(parameters->codec_id),
            parameters->width, parameters->height, track->nb_frames, parameters->extradata_size,
            parameters->format, parameters->nb_coded_side_data, has_matrix,
            has_matrix
                ? av_display_rotation_get(reinterpret_cast<const std::int32_t*>(matrix->data))
                : 0.0);
      }
    });
  };
  log_tracks("opened");

  /// Owns per-stream discovery options and preserved side data during bounded probing.
  struct ProbeOptions final {
    /// Option dictionaries indexed by the streams present before probing.
    std::vector<AVDictionary*> streams;
    /// Retained stream declarations used to restore side data lost during discovery.
    std::vector<media::codec::Packet> declarations;

    /// Release all per-stream option dictionaries on success or unwind.
    ~ProbeOptions() {
      for (auto*& options : streams)
        av_dict_free(&options);
    }
  } probe{std::vector<AVDictionary*>(format->nb_streams, nullptr),
          std::vector<media::codec::Packet>(format->nb_streams)};

  for (unsigned stream_index = 0; stream_index < format->nb_streams; ++stream_index) {
    const auto* parameters = format->streams[stream_index]->codecpar;
    if (parameters->codec_type == AVMEDIA_TYPE_VIDEO)
      limits.Declared(parameters->width, parameters->height);
    if (parameters->nb_coded_side_data > 0) {
      auto& declaration = probe.declarations[stream_index];
      declaration.reset(av_packet_alloc());
      if (!declaration)
        throw std::bad_alloc();
      AVPacket borrowed{};
      borrowed.side_data = parameters->coded_side_data;
      borrowed.side_data_elems = parameters->nb_coded_side_data;
      require_media(av_packet_copy_props(declaration.get(), &borrowed),
                    "retain prediction video metadata");
    }
    require_media(av_dict_set_int(&probe.streams[stream_index], "max_pixels",
                                  static_cast<std::int64_t>(limits.maximum_pixels), 0),
                  "bound prediction probe decoder");
  }
  // New tracks discovered during find_stream_info have no per-stream option
  // slot. Disable its internal decoders for every track, retaining demuxing,
  // parsers, timing/extradata discovery, and the existing buffered packets.
  // Only the selected codec below may allocate decoded frames, under its limit.
  require_media(av_opt_set(format, "codec_whitelist", "", 0), "bound prediction stream discovery");
  const auto inspected = avformat_find_stream_info(format, probe.streams.data());
  log_tracks("inspected");
  if (stop.stop_requested())
    return;
  require_media(inspected, "inspect prediction video");
  if (format->pb && format->pb->error < 0 && format->pb->error != AVERROR_EOF)
    require_media(format->pb->error, "read prediction video metadata");
  // Failed probe-codec admission may clear container side data before FFmpeg
  // republishes codec parameters. Restore missing declarations without replacing
  // discovered facts or enabling unbounded probe decoding.
  for (unsigned stream_index = 0; stream_index < probe.declarations.size(); ++stream_index) {
    const auto& declaration = probe.declarations[stream_index];
    if (!declaration)
      continue;
    auto* parameters = format->streams[stream_index]->codecpar;
    for (int item = 0; item < declaration->side_data_elems; ++item) {
      auto& data = declaration->side_data[item];
      if (av_packet_side_data_get(parameters->coded_side_data, parameters->nb_coded_side_data,
                                  data.type))
        continue;
      if (!av_packet_side_data_add(&parameters->coded_side_data, &parameters->nb_coded_side_data,
                                   data.type, data.data, data.size, 0))
        throw std::bad_alloc();
      data.data = nullptr;
      data.size = 0U;
    }
  }
  log_tracks("ready");
  const AVCodec* decoder = nullptr;
  video_stream = av_find_best_stream(format, AVMEDIA_TYPE_VIDEO, -1, -1, &decoder, 0);
  require_media(video_stream, "select prediction video stream");
  auto* track = format->streams[video_stream];
  limits.Declared(track->codecpar->width, track->codecpar->height);
  codec.reset(avcodec_alloc_context3(decoder));
  if (!codec)
    throw std::bad_alloc();
  require_media(avcodec_parameters_to_context(codec.get(), track->codecpar),
                "configure prediction decoder");
  int aligned_width = 1, aligned_height = 1;
  std::array<int, AV_NUM_DATA_POINTERS> stride_alignment{};
  avcodec_align_dimensions2(codec.get(), &aligned_width, &aligned_height, stride_alignment.data());
  codec->max_pixels =
      limits.DecoderPixels(*std::max_element(stride_alignment.begin(), stride_alignment.end()));
  codec->opaque = this;
  codec->get_buffer2 = [](AVCodecContext* decoder_context, AVFrame* decoded, int flags) {
    try {
      static_cast<void>(static_cast<const State*>(decoder_context->opaque)
                            ->limits.Pixels(decoder_context->width, decoder_context->height));
    } catch (...) {
      return AVERROR(EINVAL);
    }
    return avcodec_default_get_buffer2(decoder_context, decoded, flags);
  };
  hardware_attempt = false;
  if (hardware)
    for (int config_index = 0; const auto* config = avcodec_get_hw_config(decoder, config_index);
         ++config_index) {
      if (config->device_type != AV_HWDEVICE_TYPE_CUDA ||
          !(config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX))
        continue;
      if (attach_cuda_device(*codec, device_id) >= 0) {
        hardware_attempt = true;
      } else {
        av_buffer_unref(&codec->hw_device_ctx);
      }
      break;
    }
  codec->get_format = [](AVCodecContext* decoder_context, const AVPixelFormat* formats) {
    try {
      static_cast<const State*>(decoder_context->opaque)
          ->limits.Declared(decoder_context->width, decoder_context->height);
    } catch (...) {
      return AV_PIX_FMT_NONE;
    }
    // MPEG-4 can negotiate its format before publishing dimensions. The
    // software allocator checks them once known; hardware needs them now.
    if (decoder_context->hw_device_ctx && decoder_context->width > 0 && decoder_context->height > 0)
      for (auto* candidate = formats; *candidate != AV_PIX_FMT_NONE; ++candidate)
        if (*candidate == AV_PIX_FMT_CUDA)
          return *candidate;
    for (auto* candidate = formats; *candidate != AV_PIX_FMT_NONE; ++candidate) {
      const auto* descriptor = av_pix_fmt_desc_get(*candidate);
      if (descriptor && !(descriptor->flags & AV_PIX_FMT_FLAG_HWACCEL) &&
          sws_isSupportedInput(*candidate))
        return *candidate;
    }
    return AV_PIX_FMT_NONE;
  };
  require_media(avcodec_open2(codec.get(), decoder, nullptr), "open prediction decoder");
  fps = av_q2d(track->avg_frame_rate);
  if (!std::isfinite(fps) || fps <= 0.0)
    fps = av_q2d(track->r_frame_rate);
  if (!std::isfinite(fps) || fps <= 0.0)
    fps = 0.0;
  audio_read.assign(format->nb_streams, 0U);
  if (audio_delivered.empty())
    audio_delivered.resize(format->nb_streams, 0U);
  total = track->nb_frames > 0 ? static_cast<std::uint64_t>(track->nb_frames) : 0U;
  admitted = true;
}

VideoFileSource::~VideoFileSource() = default;

std::optional<VideoFrame> VideoFileSource::Next() {
  auto& state = *owner_->state;
  if (state.failed && !owner_->terminal)
    throw std::runtime_error("video source failed; create a new source to retry");
  bool entered = false;
  try {
    return owner_->Run([&]() -> std::optional<VideoFrame> {
      entered = true;
      state.ReuseFrame();
      while (!state.stop.stop_requested()) {
        const auto received = owner_->Run(
            [&] { return avcodec_receive_frame(state.codec.get(), state.frame.get()); });
        if (received == 0) {
          try {
            return owner_->Run([&] { return state.Convert(); });
          } catch (const mmltk::frameworks::gpu::CudaContextFailure&) {
            throw;
          } catch (...) {
            if (!state.CanRetrySoftware() || state.stop.stop_requested())
              throw;
            cuda_check(cudaStreamSynchronize(state.stream));
            owner_->Run([&] { state.Open(false); });
            continue;
          }
        }
        if (received < 0 && received != AVERROR(EAGAIN) && received != AVERROR_EOF &&
            state.CanRetrySoftware()) {
          owner_->Run([&] { state.Open(false); });
          continue;
        }
        if (received == AVERROR_EOF)
          return {};
        require_media(received == AVERROR(EAGAIN) ? 0 : received, "decode prediction video");
        if (state.draining)
          throw std::runtime_error("video decoder requested input after draining");
        int read;
        do {
          av_packet_unref(state.packet.get());
          read = av_read_frame(state.format, state.packet.get());
          if (read >= 0 && state.audio &&
              state.format->streams[state.packet->stream_index]->codecpar->codec_type ==
                  AVMEDIA_TYPE_AUDIO) {
            const auto track = static_cast<std::size_t>(state.packet->stream_index);
            if (track >= state.audio_read.size())
              throw std::runtime_error("video stream set changed during decoding");
            const auto ordinal = ++state.audio_read[track];
            if (ordinal > state.audio_delivered[track]) {
              if (state.packet->size < 0 || state.packet->size > 16 * 1024 * 1024)
                throw std::runtime_error("prediction audio packet exceeds bounded capacity");
              auto owned = std::make_shared<VideoAudioPacket::State>();
              if (!owned->packet)
                throw std::bad_alloc();
              require_media(av_packet_ref(owned->packet.get(), state.packet.get()),
                            "retain prediction audio packet");
              VideoAudioPacket packet;
              packet.state_ = std::move(owned);
              state.audio(packet);
              state.audio_delivered[track] = ordinal;
            }
          }
        } while (read >= 0 && state.packet->stream_index != state.video_stream &&
                 !state.stop.stop_requested());
        if (state.stop.stop_requested())
          return {};
        if (read == AVERROR_EOF) {
          state.draining = true;
          require_media(
              owner_->Run([&] { return avcodec_send_packet(state.codec.get(), nullptr); }),
              "drain prediction video");
        } else {
          require_media(read, "read prediction video");
          const auto submitted = owner_->Run(
              [&] { return avcodec_send_packet(state.codec.get(), state.packet.get()); });
          if (submitted < 0 && state.CanRetrySoftware()) {
            owner_->Run([&] { state.Open(false); });
            continue;
          }
          require_media(submitted, "submit prediction video packet");
        }
      }
      return {};
    });
  } catch (...) {
    // A context failure before entry admitted no decoder/storage work.
    // Escaping source failures forbid repeated candidate allocation; this
    // ordinary failed state does not imply unproved CUDA custody.
    if (entered)
      state.failed = true;
    throw;
  }
}

std::optional<VideoMediaInfo> VideoFileSource::media_info() const {
  const auto& source = *owner_->state;
  if (source.stop.stop_requested())
    return std::nullopt;
  if (owner_->terminal || !source.admitted || !source.format || !source.codec ||
      source.video_stream < 0 ||
      static_cast<unsigned>(source.video_stream) >= source.format->nb_streams ||
      !source.format->streams[source.video_stream] ||
      !source.format->streams[source.video_stream]->codecpar)
    throw std::logic_error("video metadata requires completed decoder admission");
  const auto* track = source.format->streams[source.video_stream];
  VideoMediaInfo result;
  const auto rotation = source.Rotation();
  result.width =
      static_cast<std::uint32_t>(rotation % 2U ? track->codecpar->height : track->codecpar->width);
  result.height =
      static_cast<std::uint32_t>(rotation % 2U ? track->codecpar->width : track->codecpar->height);
  const auto rate = track->avg_frame_rate.num > 0 && track->avg_frame_rate.den > 0
                        ? track->avg_frame_rate
                        : track->r_frame_rate;
  result.rate_numerator = rate.num;
  result.rate_denominator = rate.den;
  auto facts = std::make_shared<VideoMediaInfo::State>();
  facts->time_base = track->time_base;
  facts->origin_us = source.format->start_time == AV_NOPTS_VALUE ? 0 : source.format->start_time;
  for (unsigned index = 0; index < source.format->nb_streams; ++index) {
    const auto* input = source.format->streams[index];
    if (input->codecpar->codec_type != AVMEDIA_TYPE_AUDIO)
      continue;
    if (facts->audio.size() == 64U)
      throw std::runtime_error("video exceeds supported audio track capacity");
    if (input->codecpar->extradata_size < 0 || input->codecpar->extradata_size > 1024 * 1024)
      throw std::runtime_error("prediction audio format exceeds bounded capacity");
    auto copy = std::make_unique<VideoMediaInfo::State::Track>();
    if (!copy->parameters)
      throw std::bad_alloc();
    require_media(avcodec_parameters_copy(copy->parameters.get(), input->codecpar),
                  "copy prediction audio format");
    require_media(av_dict_copy(std::out_ptr(copy->metadata), input->metadata, 0),
                  "copy prediction audio metadata");
    copy->source = static_cast<int>(index);
    copy->disposition = input->disposition;
    copy->time_base = input->time_base;
    facts->audio.push_back(std::move(copy));
  }
  result.state_ = std::move(facts);
  return result;
}

void VideoFileSource::SetAudioConsumer(std::function<void(const VideoAudioPacket&)> consumer) {
  if (owner_->state->index)
    throw std::logic_error("audio delivery must be attached before decoding");
  owner_->state->audio = std::move(consumer);
}

double VideoFileSource::frames_per_second() const noexcept {
  return owner_->state->fps;
}

std::uint64_t VideoFileSource::frame_count() const noexcept {
  return owner_->state->total;
}
}  // namespace mmltk::backend::media::video
