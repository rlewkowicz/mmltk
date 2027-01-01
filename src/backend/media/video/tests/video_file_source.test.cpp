#include "frameworks/gpu/tests/terminal_retirement_fixture.h"
#include "test_support/gpu/cuda_test_utils.hpp"
#include <algorithm>
#include <array>
#include <span>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <unistd.h>
#include <cuda_runtime_api.h>
#include <stdexcept>
#include <limits>
#include <memory>
#include <cerrno>
#include <functional>
#include <vector>
#include <sys/wait.h>
#include <spdlog/spdlog.h>
#include "common/system/numa_memory.h"
#include <utility>
#include "test_support/async/async_test_utils.hpp"
#include "backend/media/video/video_file_source.h"
#include "backend/media/codec_resources.h"
#include "frameworks/gpu/cuda/cuda_context_scope.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "common/system/execution_policy.h"
#include "frameworks/gpu/cuda/device_execution.h"
#include "frameworks/gpu/image/device_context.h"
#include "backend/media/video/video_frame_convert.h"
#include "backend/media/video/video_cuda.h"
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/display.h>
#include <libavutil/log.h>
}
import mmltk.common.logging.mmltk_logging;

namespace mmltk::backend::media::video::test_support {
struct VideoFileSourceTestAccess final {
  static auto Limits(VideoFrameCapacity capacity) {
    return VideoFileSource::StorageLimits(capacity);
  }

  static void ConfigureLogging(void (*callback)(void*, int, const char*, va_list) = nullptr) {
    VideoFileSource::ConfigureLogging(callback);
  }

  static std::unique_ptr<VideoFileSource> Create(
      const std::filesystem::path& path, VideoFrameCapacity capacity, int device,
      std::uintptr_t stream, std::stop_token stop,
      std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner> retirement,
      mmltk::frameworks::gpu::CudaContextApi context_api) {
    return std::unique_ptr<VideoFileSource>(
        new VideoFileSource(path, capacity, device, stream, stop, std::move(retirement),
                            &cudaStreamSynchronize, context_api));
  }
};
}  // namespace mmltk::backend::media::video::test_support

namespace {
namespace media = mmltk::backend::media::video;
namespace gpu = mmltk::frameworks::gpu;
namespace test = mmltk::testsupport;
namespace sys = mmltk::common::system;
namespace logging = mmltk::common::logging;
using media::VideoFileSource;
using Access = media::test_support::VideoFileSourceTestAccess;
namespace av = mmltk::backend::media::codec;

av::Resources checked_codec(const AVCodec* selected) {
  av::Resources result(selected);
  REQUIRE(result.context);
  REQUIRE(result.frame);
  REQUIRE(result.packet);
  return result;
}

void read_video_pixels(const float* source, std::span<float> destination, cudaStream_t stream) {
  MMLTK_REQUIRE_CUDA(cudaMemcpyAsync(destination.data(), source, destination.size_bytes(),
                                     cudaMemcpyDeviceToHost, stream));
  MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(stream));
}
}  // namespace

TEST_CASE("video file source rejects remote and absent inputs", "[video]") {
  REQUIRE_THROWS_AS(VideoFileSource("https://example.invalid/video.mp4", {4U}, 0, 1U, {}),
                    std::invalid_argument);
  REQUIRE_THROWS_AS(VideoFileSource("/nonexistent/prediction-video.mp4", {4U}, 0, 1U, {}),
                    std::invalid_argument);
}

TEST_CASE("video capacity admits checked pixels and bounded replacement storage", "[video]") {
  REQUIRE_THROWS_AS(Access::Limits({0U}), std::invalid_argument);
  REQUIRE_THROWS_AS(Access::Limits({std::numeric_limits<std::size_t>::max()}),
                    std::invalid_argument);
  const auto limits = Access::Limits({4U});
  CHECK(limits.Pixels(1, 1) == 1U);
  CHECK(limits.Pixels(2, 2) == 4U);
  CHECK(limits.DecoderPixels(64) == 256);
  CHECK_THROWS_AS(limits.DecoderPixels(0), std::invalid_argument);
  CHECK_THROWS_AS(limits.Pixels(1, 5), std::invalid_argument);
  CHECK_THROWS_AS(limits.Pixels(0, 2), std::invalid_argument);
  CHECK_THROWS_AS(limits.Pixels(-1, 2), std::invalid_argument);
  CHECK_THROWS_AS(limits.Pixels(2, std::numeric_limits<int>::max()), std::invalid_argument);
  CHECK_NOTHROW(limits.Declared(0, 0));
  CHECK_NOTHROW(limits.Declared(0, 4));
  CHECK_THROWS_AS(limits.Declared(0, 5), std::invalid_argument);
  CHECK_THROWS_AS(limits.Declared(-1, 0), std::invalid_argument);
  CHECK(limits.chw_bytes == 12U * sizeof(float));
  CHECK(limits.rgb_bytes == 12U);
  CHECK(limits.pinned_bytes == sys::host_page_size());
  CHECK(limits.owned_bytes == 2U * limits.chw_bytes + 4U * limits.pinned_bytes);
  const auto page = sys::host_page_size();
  const auto rounded = Access::Limits({page / 3U + 1U});
  CHECK(rounded.pinned_bytes == 2U * page);
  // Individual tensors fit here, but simultaneous incumbents/replacements do not.
  CHECK_THROWS_AS(Access::Limits({std::numeric_limits<std::size_t>::max() / 36U + 1U}),
                  std::invalid_argument);
  const auto large = Access::Limits({(std::numeric_limits<std::size_t>::max() - 8U * page) / 36U});
  CHECK(large.owned_bytes <= std::numeric_limits<std::size_t>::max());
  CHECK(large.DecoderPixels(64) == std::numeric_limits<std::int64_t>::max());
  CHECK_THROWS_AS(large.Pixels(std::numeric_limits<int>::max() / 3 + 1, 1), std::invalid_argument);
}

TEST_CASE("local YUV video delivers sequential colors timing and EOF", "[video][gpu]") {
  const auto path = std::filesystem::temp_directory_path() /
                    ("mmltk-video-" + std::to_string(::getpid()) + ".y4m");
  const test::ScopedTestCleanup remove_file{[&] { std::filesystem::remove(path); }};
  {
    std::ofstream file(path, std::ios::binary);
    file << "YUV4MPEG2 W2 H2 F4:1 Ip A1:1 C444\n";
    for (const auto luminance : {16U, 235U}) {
      file << "FRAME\n";
      for (unsigned pixel = 0U; pixel < 4U; ++pixel)
        file.put(static_cast<char>(luminance));
      for (unsigned pixel = 0U; pixel < 8U; ++pixel)
        file.put(static_cast<char>(128U));
    }
  }
  const auto execution = gpu::resolve_device_execution(0, sys::NumaTopology::Capture());
  sys::ScopedExecutionPolicy policy(
      {execution.placement.cpus, "video-test", 0, execution.placement.numa_node, -10, false});
  const test::ScopedTestStream stream_owner(0);
  const auto stream = stream_owner.get();
  auto retirement = std::make_shared<gpu::TerminalCudaRetirementOwner>(1U);
  REQUIRE_THROWS_AS(
      media::VideoFileSource("/nonexistent/predict-video", {4U}, 0, 1U, {}, retirement),
      std::invalid_argument);
  CHECK(retirement->admission_open());
  for (auto pixels : {0U, 1U, 3U}) {
    CHECK_THROWS_AS(
        media::VideoFileSource(path, {pixels}, 0, reinterpret_cast<std::uintptr_t>(stream), {},
                               retirement),
        std::invalid_argument);
    CHECK(retirement->admission_open());
    CHECK(retirement->fact().reservations == 0U);
  }
  {
    auto source = std::make_unique<media::VideoFileSource>(path, media::VideoFrameCapacity{4U}, 0,
                                                           reinterpret_cast<std::uintptr_t>(stream),
                                                           std::stop_token{}, retirement);
    REQUIRE(source->frames_per_second() == 4.0);
    const auto metadata = source->media_info();
    REQUIRE(metadata);
    for (std::uint64_t index = 0U; index < 2U; ++index) {
      const auto frame = source->Next();
      REQUIRE(frame.has_value());
      REQUIRE(frame->index == index);
      REQUIRE(frame->width == 2U);
      REQUIRE(frame->height == 2U);
      REQUIRE(frame->presentation_seconds.has_value());
      CHECK(*frame->presentation_seconds == static_cast<double>(index) / 4.0);
      std::array<float, 12U> pixels{};
      read_video_pixels(frame->chw, pixels, stream);
      for (float value : pixels)
        CHECK(std::abs(value - static_cast<float>(index)) < 0.02F);
    }
    CHECK_FALSE(source->Next().has_value());
    gpu::DeviceContext other(0, gpu::cuda_image_copy_backend());
    other.Bind();
    CUcontext before{};
    REQUIRE(cuCtxGetCurrent(&before) == CUDA_SUCCESS);
    source.reset();
    CHECK(metadata->width == 2U);
    CHECK(metadata->height == 2U);
    CHECK(metadata->rate_numerator == 4);
    CHECK(metadata->rate_denominator == 1);
    CUcontext after{};
    REQUIRE(cuCtxGetCurrent(&after) == CUDA_SUCCESS);
    CHECK(after == before);
  }
  // The foreign context has now retired; explicitly restore this fixture's
  // stream owner before constructing another decoder.
  MMLTK_REQUIRE_CUDA(cudaSetDevice(0));
  CHECK(retirement->admission_open());
  CHECK(retirement->fact().reservations == 0U);
  {
    media::VideoFileSource source(
        path, {4U}, 0, reinterpret_cast<std::uintptr_t>(stream), {}, retirement,
        +[](cudaStream_t value) -> cudaError_t {
          const auto status = cudaStreamSynchronize(value);
          return status == cudaSuccess ? cudaErrorUnknown : status;
        });
    REQUIRE(source.Next());
  }
  CHECK_FALSE(retirement->admission_open());
  CHECK(retirement->fact().occupancy == 1U);
  for (unsigned attempt = 0U; attempt < 4U; ++attempt)
    CHECK_THROWS(media::VideoFileSource(path, {4U}, 0, reinterpret_cast<std::uintptr_t>(stream), {},
                                        retirement));
  CHECK(retirement->fact().occupancy == 1U);
  MMLTK_REQUIRE_CUDA(cudaSetDevice(0));
  std::stop_source stop;
  stop.request_stop();
  media::VideoFileSource cancelled(path, {4U}, 0, reinterpret_cast<std::uintptr_t>(stream),
                                   stop.get_token());
  CHECK_FALSE(cancelled.Next().has_value());
  CHECK_FALSE(cancelled.media_info().has_value());
}

namespace {
void write_rotated_video(const std::filesystem::path& path, double rotation, int width = 64,
                         int height = 32, const char* muxer = "mp4",
                         AVCodecID codec_id = AV_CODEC_ID_MPEG4) {
  AVFormatContext* output = nullptr;
  REQUIRE(avformat_alloc_output_context2(&output, nullptr, muxer, path.c_str()) >= 0);
  const test::ScopedTestCleanup release_output{[&] {
    if (output->pb)
      avio_closep(&output->pb);
    avformat_free_context(output);
  }};
  const auto* encoder = avcodec_find_encoder(codec_id);
  REQUIRE(encoder);
  auto [codec, frame, packet] = checked_codec(encoder);
  const bool rgb = codec_id == AV_CODEC_ID_PNG;
  codec->width = width;
  codec->height = height;
  codec->pix_fmt = rgb ? AV_PIX_FMT_RGB24 : AV_PIX_FMT_YUV420P;
  const int rate = codec_id == AV_CODEC_ID_MPEG2VIDEO ? 25 : 4;
  codec->time_base = {1, rate};
  codec->framerate = {rate, 1};
  codec->max_b_frames = rgb ? 0 : 2;
  if (output->oformat->flags & AVFMT_GLOBALHEADER)
    codec->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
  REQUIRE(avcodec_open2(codec.get(), encoder, nullptr) >= 0);
  auto* track = avformat_new_stream(output, nullptr);
  REQUIRE(track);
  track->time_base = codec->time_base;
  REQUIRE(avcodec_parameters_from_context(track->codecpar, codec.get()) >= 0);
  auto* matrix = av_packet_side_data_new(&track->codecpar->coded_side_data,
                                         &track->codecpar->nb_coded_side_data,
                                         AV_PKT_DATA_DISPLAYMATRIX, 9U * sizeof(std::int32_t), 0);
  REQUIRE(matrix);
  av_display_rotation_set(reinterpret_cast<std::int32_t*>(matrix->data), rotation);
  REQUIRE(avio_open(&output->pb, path.c_str(), AVIO_FLAG_WRITE) >= 0);
  REQUIRE(avformat_write_header(output, nullptr) >= 0);
  frame->format = codec->pix_fmt;
  frame->width = codec->width;
  frame->height = codec->height;
  REQUIRE(av_frame_get_buffer(frame.get(), 32) >= 0);
  const auto drain = [&] {
    while (true) {
      const auto status = avcodec_receive_packet(codec.get(), packet.get());
      if (status == AVERROR(EAGAIN) || status == AVERROR_EOF)
        break;
      REQUIRE(status >= 0);
      packet->duration = 1;
      av_packet_rescale_ts(packet.get(), codec->time_base, track->time_base);
      packet->stream_index = track->index;
      REQUIRE(av_interleaved_write_frame(output, packet.get()) >= 0);
      av_packet_unref(packet.get());
    }
  };
  for (int index = 0; index < 5; ++index) {
    REQUIRE(av_frame_make_writable(frame.get()) >= 0);
    if (rgb) {
      for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x)
          std::fill_n(frame->data[0] + y * frame->linesize[0] + x * 3, 3,
                      x < width / 2 ? 0U : 255U);
    } else {
      for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x)
          frame->data[0][y * frame->linesize[0] + x] = x < width / 2 ? 16U : 235U;
      for (int plane = 1; plane < 3; ++plane)
        for (int y = 0; y < height / 2; ++y)
          std::fill_n(frame->data[plane] + y * frame->linesize[plane], width / 2, 128U);
    }
    frame->pts = index;
    REQUIRE(avcodec_send_frame(codec.get(), frame.get()) >= 0);
    drain();
  }
  REQUIRE(avcodec_send_frame(codec.get(), nullptr) >= 0);
  drain();
  REQUIRE(av_write_trailer(output) >= 0);
}
}  // namespace

namespace {
int isolated_process(const std::function<int()>& body) {
  const auto child = ::fork();
  if (child < 0)
    return -1;
  if (child == 0) {
    try {
      ::_exit(body());
    } catch (...) {
      ::_exit(127);
    }
  }
  int status = 0;
  pid_t waited;
  do {
    waited = ::waitpid(child, &status, 0);
  } while (waited < 0 && errno == EINTR);
  return waited == child && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

struct LogDispatchCount final {
  const AVClass* av_class = nullptr;
  int calls = 0;
};

void count_log_dispatch(void* context, int, const char*, va_list) {
  if (context)
    ++static_cast<LogDispatchCount*>(context)->calls;
}
}  // namespace

TEST_CASE("video logging disables callback dispatch and preserves independent process state",
          "[video]") {
  const auto index = GENERATE(0U, 1U, 2U, 3U, 4U, 5U, 6U);
  const std::array levels{spdlog::level::off,     spdlog::level::trace, spdlog::level::debug,
                          spdlog::level::info,    spdlog::level::warn,  spdlog::level::err,
                          spdlog::level::critical};
  const std::array admissions{AV_LOG_QUIET,   AV_LOG_TRACE, AV_LOG_DEBUG, AV_LOG_INFO,
                              AV_LOG_WARNING, AV_LOG_ERROR, AV_LOG_FATAL};
  const auto original_application = logging::level();
  const auto original_ffmpeg = av_log_get_level();
  const auto log_path =
      std::filesystem::temp_directory_path() /
      ("mmltk-video-log-" + std::to_string(::getpid()) + "-" + std::to_string(index));
  const auto nested_log_path = log_path.string() + "-nested";
  const test::ScopedTestCleanup remove_logs{[&] {
    std::filesystem::remove(log_path);
    std::filesystem::remove(nested_log_path);
  }};
  // FFmpeg provides no callback getter. Process custody restores even an
  // independently installed callback without guessing/resetting parent state.
  // Invoke the private setup directly: a once_flag inherited from an earlier
  // decoder test must neither skip this case nor be reset in production.
  CHECK(isolated_process([&] {
          logging::initialize({.app_name = "video-parent-log-test",
                               .level = spdlog::level::warn,
                               .log_file = log_path});
          av_log_set_level(AV_LOG_DEBUG);
          av_log_set_callback(&count_log_dispatch);
          const auto result = isolated_process([&] {
            logging::initialize({.app_name = "video-logging-test",
                                 .level = levels[index],
                                 .log_file = nested_log_path});
            av_log_set_level(AV_LOG_VERBOSE);
            av_log_set_callback(&count_log_dispatch);
            bool rejected = false;
            try {
              media::VideoFileSource source("/nonexistent/video-logging", {4U}, 0, 1U, {});
            } catch (const std::invalid_argument&) {
              rejected = true;
            }
            if (!rejected || av_log_get_level() != AV_LOG_VERBOSE)
              return 1;
            LogDispatchCount context;
            av_log(&context, AV_LOG_TRACE, "invalid path retains callback");
            if (context.calls != 1)
              return 2;
            Access::ConfigureLogging(&count_log_dispatch);
            if (av_log_get_level() != admissions[index])
              return 3;
            context.calls = 0;
            av_log(&context, AV_LOG_TRACE, "actual callback dispatch");
            av_log(&context, AV_LOG_PANIC, "actual callback dispatch");
            if (context.calls != (levels[index] == spdlog::level::off ? 0 : 2))
              return 4;
            Access::ConfigureLogging();
            for (int decoration : {0, AV_LOG_C(134)}) {
              int suppressed = -1;
              int admitted = -1;
              const auto rejected_level =
                  levels[index] == spdlog::level::off ? AV_LOG_PANIC : admissions[index] + 8;
              av_log(nullptr, rejected_level | decoration, "hidden%n", &suppressed);
              if (suppressed != -1)
                return 5;
              if (levels[index] != spdlog::level::off) {
                av_log(nullptr, admissions[index] | decoration, "visible%n", &admitted);
                if (admitted != 7)
                  return 6;
              }
            }
            return 0;
          });
          if (result != 0)
            return result;
          if (logging::level() != spdlog::level::warn || av_log_get_level() != AV_LOG_DEBUG)
            return 7;
          LogDispatchCount context;
          av_log(&context, AV_LOG_DEBUG, "independent callback retained");
          return context.calls == 1 ? 0 : 8;
        }) == 0);
  CHECK(logging::level() == original_application);
  CHECK(av_log_get_level() == original_ffmpeg);
}

TEST_CASE("local video display rotations preserve decoded pixels and delayed frame drain",
          "[video][gpu]") {
  const test::ScopedTestStream stream_owner(0);
  const auto stream = stream_owner.get();
  for (int rotation : {0, 90, 180, 270}) {
    const auto path = std::filesystem::temp_directory_path() /
                      ("mmltk-rotated-" + std::to_string(::getpid()) + ".mp4");
    const test::ScopedTestCleanup remove{[&] { std::filesystem::remove(path); }};
    write_rotated_video(path, rotation);
    // FFmpeg also applies max_pixels to padded MPEG-4 scratch storage.
    media::VideoFileSource source(path, {256U * 256U}, 0, reinterpret_cast<std::uintptr_t>(stream),
                                  {});
    std::uint64_t count = 0;
    std::optional<double> previous;
    while (const auto frame = source.Next()) {
      REQUIRE(frame->index == count++);
      REQUIRE(frame->width == (rotation % 180 ? 32U : 64U));
      REQUIRE(frame->height == (rotation % 180 ? 64U : 32U));
      REQUIRE(frame->presentation_seconds);
      if (previous)
        CHECK(*frame->presentation_seconds > *previous);
      previous = frame->presentation_seconds;
      std::array<float, 64U * 32U * 3U> pixels{};
      read_video_pixels(frame->chw, pixels, stream);
      const auto low = rotation == 0     ? 8U * 64U + 8U
                       : rotation == 90  ? 8U * 32U + 8U
                       : rotation == 180 ? 8U * 64U + 56U
                                         : 56U * 32U + 8U;
      const auto high = rotation == 0     ? 8U * 64U + 56U
                        : rotation == 90  ? 56U * 32U + 8U
                        : rotation == 180 ? 8U * 64U + 8U
                                          : 8U * 32U + 8U;
      CHECK(pixels[low] < 0.1F);
      CHECK(pixels[high] > 0.9F);
    }
    CHECK(count == 5U);
    CHECK_FALSE(source.Next());
  }
}

TEST_CASE("video resolution growth stays bounded and failed admission preserves prior pixels",
          "[video][gpu]") {
  const auto base = "mmltk-growing-" + std::to_string(::getpid());
  const auto path = std::filesystem::temp_directory_path() / (base + ".png");
  const auto part = std::filesystem::temp_directory_path() / (base + "-part.png");
  const test::ScopedTestCleanup remove{[&] {
    std::filesystem::remove(path);
    std::filesystem::remove(part);
  }};
  {
    std::ofstream output(path, std::ios::binary);
    // PNG has no hardware decoder and admits dimension changes per image.
    // Cross a host page, reuse a smaller extent, then reject an oversized one.
    for (int width : {32, 64, 32, 96}) {
      write_rotated_video(part, 0.0, width, 32, "image2pipe", AV_CODEC_ID_PNG);
      std::ifstream input(part, std::ios::binary);
      output << input.rdbuf();
      REQUIRE(output.good());
    }
  }
  {
    av::Owned<AVFormatContext, avformat_close_input> initial;
    REQUIRE(avformat_open_input(std::out_ptr(initial), path.c_str(), nullptr, nullptr) >= 0);
    REQUIRE(initial->nb_streams > 0U);
    CHECK(initial->streams[0]->codecpar->width == 0);
    CHECK(initial->streams[0]->codecpar->height == 0);
  }
  const auto execution = gpu::resolve_device_execution(0, sys::NumaTopology::Capture());
  sys::ScopedExecutionPolicy policy(
      {execution.placement.cpus, "video-growth", 0, execution.placement.numa_node, -10, false});
  const test::ScopedTestStream stream_owner(0);
  const auto stream = stream_owner.get();
  unsigned context_calls = 0U;
  gpu::CudaContextApi api{&context_calls,
                          [](void* count, CUcontext* context) noexcept {
                            ++*static_cast<unsigned*>(count);
                            return cuCtxGetCurrent(context);
                          },
                          [](void* count, CUcontext context) noexcept {
                            ++*static_cast<unsigned*>(count);
                            return cuCtxSetCurrent(context);
                          }};
  auto retirement = std::make_shared<gpu::TerminalCudaRetirementOwner>(1U);
  auto source = Access::Create(path, {64U * 32U}, 0, reinterpret_cast<std::uintptr_t>(stream), {},
                               retirement, api);
  std::optional<media::VideoFrame> previous;
  std::vector<float> completed;
  const float* high_water = nullptr;
  unsigned count = 0U;
  bool rejected = false;
  try {
    while (const auto frame = source->Next()) {
      REQUIRE(count < 15U);
      CHECK(frame->index == count);
      CHECK(frame->width == (count >= 5U && count < 10U ? 64U : 32U));
      CHECK(frame->height == 32U);
      if (count == 5U)
        high_water = frame->chw;
      if (count > 5U)
        CHECK(frame->chw == high_water);
      completed.resize(static_cast<std::size_t>(frame->width) * frame->height * 3U);
      read_video_pixels(frame->chw, completed, stream);
      CHECK(completed[8U * frame->width + 8U] < 0.01F);
      CHECK(completed[8U * frame->width + frame->width - 8U] > 0.99F);
      previous = frame;
      ++count;
    }
  } catch (const std::runtime_error& error) {
    const std::string message = error.what();
    CHECK((message.starts_with("decode prediction video:") ||
           message.starts_with("submit prediction video packet:")));
    rejected = true;
  }
  REQUIRE(rejected);
  REQUIRE(count == 15U);
  REQUIRE(previous);
  const auto calls_after_failure = context_calls;
  for (unsigned attempt = 0; attempt < 4U; ++attempt)
    CHECK_THROWS_AS(source->Next(), std::runtime_error);
  CHECK(context_calls == calls_after_failure);
  std::vector<float> retained(completed.size());
  read_video_pixels(previous->chw, retained, stream);
  CHECK(retained == completed);
  source.reset();
  CHECK(retirement->admission_open());
  CHECK(retirement->fact().occupancy == 0U);
  CHECK(retirement->fact().reservations == 0U);
}

TEST_CASE("video probing discovers late streams and preserves decoded timing facts",
          "[video][gpu]") {
  const auto path = std::filesystem::temp_directory_path() /
                    ("mmltk-discovered-" + std::to_string(::getpid()) + ".mpg");
  const test::ScopedTestCleanup remove{[&] { std::filesystem::remove(path); }};
  write_rotated_video(path, 0.0, 64, 32, "mpeg", AV_CODEC_ID_MPEG2VIDEO);
  av::Owned<AVFormatContext, avformat_close_input> reference;
  REQUIRE(avformat_open_input(std::out_ptr(reference), path.c_str(), nullptr, nullptr) >= 0);
  const auto before = reference->nb_streams;
  REQUIRE(avformat_find_stream_info(reference.get(), nullptr) >= 0);
  REQUIRE(reference->nb_streams > before);
  const AVCodec* decoder = nullptr;
  const auto selected =
      av_find_best_stream(reference.get(), AVMEDIA_TYPE_VIDEO, -1, -1, &decoder, 0);
  REQUIRE(selected >= 0);
  const auto* track = reference->streams[selected];
  double rate = av_q2d(track->avg_frame_rate);
  if (!std::isfinite(rate) || rate <= 0.0)
    rate = av_q2d(track->r_frame_rate);
  REQUIRE(rate > 0.0);
  auto [codec, decoded, packet] = checked_codec(decoder);
  REQUIRE(avcodec_parameters_to_context(codec.get(), track->codecpar) >= 0);
  REQUIRE(avcodec_open2(codec.get(), decoder, nullptr) >= 0);
  std::vector<std::optional<double>> timestamps;
  const auto receive = [&] {
    while (true) {
      const auto status = avcodec_receive_frame(codec.get(), decoded.get());
      if (status == AVERROR(EAGAIN) || status == AVERROR_EOF)
        break;
      REQUIRE(status >= 0);
      REQUIRE(timestamps.size() < 5U);
      if (decoded->best_effort_timestamp == AV_NOPTS_VALUE)
        timestamps.emplace_back();
      else
        timestamps.emplace_back(static_cast<double>(decoded->best_effort_timestamp) *
                                av_q2d(track->time_base));
      av_frame_unref(decoded.get());
    }
  };
  while (true) {
    const auto status = av_read_frame(reference.get(), packet.get());
    if (status == AVERROR_EOF)
      break;
    REQUIRE(status >= 0);
    // CLEANUP-IGNORE: These independent FFmpeg decoder oracles enforce different demux and frame-receive error policies; the matched suffix omits those policies and their separate pixel/timestamp
    // checks.
    if (packet->stream_index == selected) {
      REQUIRE(avcodec_send_packet(codec.get(), packet.get()) >= 0);
      receive();
    }
    av_packet_unref(packet.get());
  }
  REQUIRE(avcodec_send_packet(codec.get(), nullptr) >= 0);
  receive();
  REQUIRE(timestamps.size() == 5U);
  REQUIRE(timestamps.front());
  const auto execution = gpu::resolve_device_execution(0, sys::NumaTopology::Capture());
  sys::ScopedExecutionPolicy policy(
      {execution.placement.cpus, "video-discovery", 0, execution.placement.numa_node, -10, false});
  const test::ScopedTestStream stream_owner(0);
  const auto stream = stream_owner.get();
  media::VideoFileSource source(path, {64U * 32U}, 0, reinterpret_cast<std::uintptr_t>(stream), {});
  CHECK(source.frame_count() ==
        static_cast<std::uint64_t>(std::max<std::int64_t>(0, track->nb_frames)));
  std::optional<double> previous;
  std::uint64_t count = 0U;
  while (const auto frame = source.Next()) {
    CHECK(frame->index == count++);
    CHECK(frame->width == 64U);
    CHECK(frame->height == 32U);
    // MPEG program streams may omit the final delayed frame's timestamp.
    // Preserve that source fact; playback owns the declared-FPS fallback.
    REQUIRE(frame->presentation_seconds.has_value() == timestamps.at(frame->index).has_value());
    if (frame->presentation_seconds) {
      CHECK(std::abs(*frame->presentation_seconds - *timestamps.at(frame->index)) < 0.001);
      if (previous)
        CHECK(std::abs(*frame->presentation_seconds - *previous - 1.0 / rate) < 0.001);
    }
    previous = frame->presentation_seconds;
    CHECK(std::abs(source.frames_per_second() - rate) < 0.001);
  }
  CHECK(count == 5U);
}

TEST_CASE("video matrix defaults and exceptions depend on the producing decoder",
          "[video][color]") {
  using namespace mmltk::backend::media::video;
  const auto source = GENERATE(VideoColorSource::File, VideoColorSource::Phone);
  const bool file = source == VideoColorSource::File;
  AVFrame frame{};
  frame.color_range = GENERATE(AVCOL_RANGE_JPEG, AVCOL_RANGE_MPEG, AVCOL_RANGE_UNSPECIFIED);
  VideoColorConversion color;
  const auto check = [&](AVColorSpace space, float red, float blue) {
    frame.colorspace = space;
    color.full_range = frame.color_range != AVCOL_RANGE_JPEG;
    apply_frame_color(color, frame, source);
    CHECK(color.kr == red);
    CHECK(color.kb == blue);
    CHECK(color.full_range == (frame.color_range == AVCOL_RANGE_JPEG));
  };
  check(AVCOL_SPC_UNSPECIFIED, file ? 0.299F : 0.2126F, file ? 0.114F : 0.0722F);
  check(AVCOL_SPC_BT709, 0.2126F, 0.0722F);
  check(AVCOL_SPC_FCC, file ? 0.30F : 0.299F, file ? 0.11F : 0.114F);
  check(AVCOL_SPC_BT2020_NCL, 0.2627F, 0.0593F);
  check(AVCOL_SPC_SMPTE240M, file ? 0.212F : 0.299F, file ? 0.087F : 0.114F);
  check(AVCOL_SPC_RESERVED, 0.299F, 0.114F);
}

TEST_CASE("video plane assignment preserves source window, rotation, range and output order",
          "[video][color]") {
  using namespace mmltk::backend::media::video;
  using mmltk::frameworks::gpu::SourceChannels;
  std::array<std::uint8_t, 128> bytes{};
  VideoColorConversion color;
  color.source_x = 1;
  color.source_y = 3;
  color.source_width = 4;
  color.source_height = 6;
  color.clockwise_quarters = 3;
  color.order = SourceChannels::Rgb;
  color.full_range = true;
  color.set_matrix(VideoColorConversion::bt709);
  const auto source = GENERATE(SourceChannels::Bgr, SourceChannels::Rgb);
  if (source == SourceChannels::Bgr)
    color.assign_packed<SourceChannels::Bgr>(bytes.data(), 16);
  else
    color.assign_packed<SourceChannels::Rgb>(bytes.data(), 16);
  CHECK(color.rgb);
  CHECK(color.chroma_x == 0);
  CHECK(color.chroma_y == 0);
  for (int i = 0; i < 3; ++i) {
    const auto& plane = color.planes[i];
    CHECK(plane.data == bytes.data());
    CHECK(plane.pitch == 16);
    CHECK(plane.step == 3);
    CHECK(plane.offset == (source == SourceChannels::Bgr ? 2 - i : i));
    CHECK(plane.depth == 8);
    CHECK(plane.shift == 0);
  }
  color.assign_nv12(bytes.data(), 8, bytes.data() + 80, 12);
  CHECK_FALSE(color.rgb);
  CHECK(color.chroma_x == 1);
  CHECK(color.chroma_y == 1);
  for (int i = 0; i < 3; ++i) {
    const auto& plane = color.planes[i];
    CHECK(plane.data == bytes.data() + (i ? 80 : 0));
    CHECK(plane.pitch == (i ? 12U : 8U));
    CHECK(plane.step == (i ? 2 : 1));
    CHECK(plane.offset == (i == 2 ? 1 : 0));
    CHECK(plane.depth == 8);
    CHECK(plane.shift == 0);
  }
  CHECK(color.source_x == 1);
  CHECK(color.source_y == 3);
  CHECK(color.source_width == 4);
  CHECK(color.source_height == 6);
  CHECK(color.clockwise_quarters == 3);
  CHECK(color.order == SourceChannels::Rgb);
  CHECK(color.full_range);
  CHECK(color.kr == 0.2126F);
  CHECK(color.kb == 0.0722F);
}

TEST_CASE("video conversion covers tall narrow frames beyond one CUDA grid", "[video][gpu]") {
  using namespace mmltk::backend::media::video;
  constexpr std::uint32_t grid_rows = 65535U * 16U;
  const auto height = GENERATE_COPY(grid_rows, grid_rows + 1U);
  MMLTK_REQUIRE_CUDA(cudaSetDevice(0));
  std::uint8_t* device = nullptr;
  float* output = nullptr;
  MMLTK_REQUIRE_CUDA(
      cudaMalloc(reinterpret_cast<void**>(&device), static_cast<std::size_t>(height) * 3U));
  const test::ScopedTestCleanup release_input{[&] { static_cast<void>(cudaFree(device)); }};
  MMLTK_REQUIRE_CUDA(cudaMalloc(reinterpret_cast<void**>(&output),
                                static_cast<std::size_t>(height) * 3U * sizeof(float)));
  const test::ScopedTestCleanup release_output{[&] { static_cast<void>(cudaFree(output)); }};
  const std::array values{32U, 128U, 224U};
  VideoColorConversion conversion;
  conversion.rgb = true;
  conversion.chroma_x = 0;
  conversion.chroma_y = 0;
  for (unsigned channel = 0U; channel < values.size(); ++channel) {
    auto* plane = device + static_cast<std::size_t>(channel) * height;
    MMLTK_REQUIRE_CUDA(cudaMemset(plane, static_cast<int>(values[channel]), height));
    conversion.planes[channel] = {plane, 1U, 1, 0, 0, 8};
  }
  MMLTK_REQUIRE_CUDA(cudaMemset(output, 0, static_cast<std::size_t>(height) * 3U * sizeof(float)));
  REQUIRE(convert_video_chw(conversion, 1U, height, output, 0U) == cudaSuccess);
  MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(nullptr));
  for (unsigned channel = 0U; channel < values.size(); ++channel) {
    for (auto row : {0U, grid_rows - 1U, height - 1U}) {
      float value = 0.0F;
      MMLTK_REQUIRE_CUDA(cudaMemcpy(&value,
                                    output + static_cast<std::size_t>(channel) * height + row,
                                    sizeof(value), cudaMemcpyDeviceToHost));
      CHECK(std::abs(value - static_cast<float>(values[channel]) / 255.0F) < 0.00001F);
    }
  }
}

TEST_CASE("video conversion preserves planar and semiplanar channel layouts", "[video][gpu]") {
  using namespace mmltk::backend::media::video;
  MMLTK_REQUIRE_CUDA(cudaSetDevice(0));
  std::uint8_t* device = nullptr;
  float* output = nullptr;
  MMLTK_REQUIRE_CUDA(cudaMalloc(reinterpret_cast<void**>(&device), 12U));
  const test::ScopedTestCleanup release_input{[&] { static_cast<void>(cudaFree(device)); }};
  MMLTK_REQUIRE_CUDA(cudaMalloc(reinterpret_cast<void**>(&output), 12U * sizeof(float)));
  const test::ScopedTestCleanup release_output{[&] { static_cast<void>(cudaFree(output)); }};
  for (bool semiplanar : {false, true}) {
    const std::array<std::uint8_t, 12U> bytes{235, 235, 235, 235, 128, 128,
                                              128, 128, 128, 128, 128, 128};
    MMLTK_REQUIRE_CUDA(cudaMemcpy(device, bytes.data(), bytes.size(), cudaMemcpyHostToDevice));
    VideoColorConversion conversion;
    if (semiplanar)
      conversion.assign_nv12(device, 2, device + 4, 4);
    else {
      conversion.planes[0] = {device, 2U};
      conversion.planes[1] = {device + 4, 1U};
      conversion.planes[2] = {device + 5, 1U};
    }
    REQUIRE(convert_video_chw(conversion, 2U, 2U, output, 0U) == cudaSuccess);
    std::array<float, 12U> pixels{};
    MMLTK_REQUIRE_CUDA(cudaMemcpy(pixels.data(), output, sizeof(pixels), cudaMemcpyDeviceToHost));
    for (auto value : pixels)
      CHECK(std::abs(value - 1.0F) < 0.01F);
  }
}

TEST_CASE("video exact context transitions seal the existing owner before further decoding",
          "[video][gpu][context]") {
  enum class Stage {
    Construction,
    Next,
    Destruction
  };
  const auto stage = GENERATE(Stage::Construction, Stage::Next, Stage::Destruction);
  const bool query = GENERATE(false, true);
  const bool repeated = GENERATE(false, true);
  const auto path = std::filesystem::temp_directory_path() /
                    ("mmltk-video-context-" + std::to_string(::getpid()) + ".y4m");
  const test::ScopedTestCleanup remove{[&] { std::filesystem::remove(path); }};
  {
    std::ofstream file(path, std::ios::binary);
    file << "YUV4MPEG2 W2 H2 F4:1 Ip A1:1 C444\nFRAME\n";
    for (auto value : {16, 128, 128})
      for (unsigned pixel = 0; pixel < 4U; ++pixel)
        file.put(static_cast<char>(value));
  }
  const auto execution = gpu::resolve_device_execution(0, sys::NumaTopology::Capture());
  sys::ScopedExecutionPolicy policy(
      {execution.placement.cpus, "video-context", 0, execution.placement.numa_node, -10, false});
  const test::ScopedTestStream stream_owner(0);
  const auto stream = stream_owner.get();

  struct Driver final {
    bool armed;
    bool query;
    bool repeated;
    unsigned failures = 0U;
    unsigned calls = 0U;
    unsigned sets = 0U;
    CUcontext caller = nullptr;
  } driver{stage == Stage::Construction, query, repeated};

  gpu::CudaContextApi api{&driver,
                          [](void* opaque, CUcontext* value) noexcept {
                            auto& injected = *static_cast<Driver*>(opaque);
                            ++injected.calls;
                            if (injected.armed && injected.query)
                              return CUDA_ERROR_INVALID_CONTEXT;
                            return cuCtxGetCurrent(value);
                          },
                          [](void* opaque, CUcontext value) noexcept {
                            auto& injected = *static_cast<Driver*>(opaque);
                            ++injected.calls;
                            const auto result = cuCtxSetCurrent(value);
                            if (++injected.sets > 1U && injected.armed && !injected.query &&
                                value == injected.caller &&
                                (injected.repeated || injected.failures == 0U)) {
                              ++injected.failures;
                              return CUDA_ERROR_INVALID_CONTEXT;
                            }
                            return result;
                          }};
  auto authority = std::make_shared<gpu::TerminalCudaRetirementOwner>(1U);
  std::unique_ptr<VideoFileSource> source;
  const auto create = [&] {
    source = media::test_support::VideoFileSourceTestAccess::Create(
        path, {4U}, 0, reinterpret_cast<std::uintptr_t>(stream), std::stop_token{}, authority, api);
  };
  const bool terminal = query || repeated;
  if (stage == Stage::Construction) {
    // Initial construction also restores the already-current source context.
    REQUIRE(cuCtxGetCurrent(&driver.caller) == CUDA_SUCCESS);
    CHECK_THROWS(create());
  } else {
    create();
    // An unrelated isolated caller on the same device must be restored exactly.
    gpu::DeviceContext caller(0, gpu::cuda_image_copy_backend());
    caller.Bind();
    REQUIRE(cuCtxGetCurrent(&driver.caller) == CUDA_SUCCESS);
    driver.armed = true;
    if (stage == Stage::Next) {
      CHECK_THROWS_AS(source->Next(), gpu::CudaContextFailure);
      if (terminal) {
        const auto calls = driver.calls;
        CHECK_THROWS_AS(source->Next(), gpu::CudaContextFailure);
        CHECK(driver.calls == calls);
      }
      driver.armed = false;
    }
    source.reset();
    CUcontext restored{};
    REQUIRE(cuCtxGetCurrent(&restored) == CUDA_SUCCESS);
    CHECK(restored == driver.caller);
  }
  gpu::test_support::check_terminal_occupancy(*authority, terminal);
  CHECK(authority->fact().reservations == 0U);
}

TEST_CASE("cancelled video context admission publishes no metadata and releases reservations",
          "[video][gpu][context]") {
  const bool at_entry = GENERATE(false, true);
  const auto path = std::filesystem::temp_directory_path() /
                    ("mmltk-video-stop-entry-" + std::to_string(::getpid()) + ".y4m");
  const test::ScopedTestCleanup remove{[&] { std::filesystem::remove(path); }};
  {
    std::ofstream file(path, std::ios::binary);
    file << "YUV4MPEG2 W2 H2 F4:1 Ip A1:1 C444\nFRAME\n";
    for (auto value : {16, 128, 128})
      for (unsigned pixel = 0; pixel < 4; ++pixel)
        file.put(static_cast<char>(value));
  }
  const auto execution = gpu::resolve_device_execution(0, sys::NumaTopology::Capture());
  sys::ScopedExecutionPolicy policy(
      {execution.placement.cpus, "video-stop-entry", 0, execution.placement.numa_node, -10, false});
  const test::ScopedTestStream stream(0);

  struct Driver final {
    std::stop_source stop;
    bool at_entry;
    unsigned queries = 0;
  } driver{{}, at_entry};

  gpu::CudaContextApi api{&driver,
                          [](void* opaque, CUcontext* value) noexcept {
                            auto& state = *static_cast<Driver*>(opaque);
                            const auto result = cuCtxGetCurrent(value);
                            if (++state.queries == 1U && !state.at_entry)
                              state.stop.request_stop();
                            return result;
                          },
                          [](void* opaque, CUcontext value) noexcept {
                            auto& state = *static_cast<Driver*>(opaque);
                            if (state.at_entry)
                              state.stop.request_stop();
                            return cuCtxSetCurrent(value);
                          }};
  auto retirement = std::make_shared<gpu::TerminalCudaRetirementOwner>(1U);
  {
    auto source = media::test_support::VideoFileSourceTestAccess::Create(
        path, {4U}, 0, reinterpret_cast<std::uintptr_t>(stream.get()), driver.stop.get_token(),
        retirement, api);
    REQUIRE(driver.stop.stop_requested());
    CHECK_FALSE(source->media_info());
    CHECK_FALSE(source->Next());
  }
  CHECK(retirement->admission_open());
  CHECK(retirement->fact().occupancy == 0U);
  CHECK(retirement->fact().reservations == 0U);
}
