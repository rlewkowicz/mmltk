#pragma once
#include "video_media.h"
#include <cstddef>
#include <cstdarg>
#include <cuda_runtime_api.h>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>

namespace mmltk::frameworks::gpu {
class TerminalCudaRetirementOwner;
struct CudaContextApi;
}  // namespace mmltk::frameworks::gpu

namespace mmltk::backend::media::video {
/// Access points for exercising video admission and storage behavior in native fixtures.
namespace test_support {
/// Friend fixture allowed to inspect decoder limits and inject context behavior.
struct VideoFileSourceTestAccess;
}  // namespace test_support

/// Borrowed normalized image and timing for one decoded video sample.
struct VideoFrame final {
  /// Borrows normalized RGB device planes until the next read or destruction, with all consumer
  /// work ordered onto the source stream.
  const float* chw = nullptr;
  /// Oriented output width in pixels.
  std::uint32_t width = 0U;
  /// Oriented output height in pixels.
  std::uint32_t height = 0U;
  /// Zero-based ordinal in decoded output order.
  std::uint64_t index = 0U;
  /// Best-effort presentation time in seconds when available and finite.
  std::optional<double> presentation_seconds;
  /// Original frame timestamps and time base for output synchronization.
  VideoTiming timing{};
};

/// Caller-provided admission budget for decoded source images. Media enforces admission against
/// this limit.
struct VideoFrameCapacity final {
  /// Positive upper bound on the number of pixels in one decoded image.
  std::size_t maximum_pixels;
};

/// Owns decoder and reusable GPU and pinned storage while borrowing the supplied stream and CUDA
/// context through destruction. Next settles decoder reads before releasing frame storage. The
/// returned CHW view lasts until the next call. Order GPU reads or enqueue their completion wait on
/// the supplied stream before then. Destruction settles consumers. Retry an escaping source-work
/// failure with a fresh source.
class VideoFileSource final {
public:
  /// Open a local regular file on a nonnull stream in the current context, with hardware decoding
  /// preferred and software fallback available.
  VideoFileSource(
      const std::filesystem::path&, VideoFrameCapacity, int device, std::uintptr_t stream,
      std::stop_token,
      std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner> retirement = {},
      decltype(&cudaStreamSynchronize) settle = &cudaStreamSynchronize);
  /// Settle stream-ordered consumers before release, retaining any storage with unproved
  /// completion.
  ~VideoFileSource();
  /// Prevent sharing decoder position and reusable frame storage by copy.
  VideoFileSource(const VideoFileSource&) = delete;
  /// Disallow reassignment of a decoder’s context and consumer obligations.
  VideoFileSource& operator=(const VideoFileSource&) = delete;
  /// Returns the next frame or no value on end or cancellation, requiring prior readers ordered on
  /// the stream and a fresh source after decoding failure.
  [[nodiscard]] std::optional<VideoFrame> Next();
  /// Copies independent metadata for at most 64 audio tracks with up to 1 MiB of codec data each,
  /// returning no value on cancellation and throwing on invalid admission.
  [[nodiscard]] std::optional<VideoMediaInfo> media_info() const;
  /// Attach or clear synchronous audio delivery before the first decoded frame, with a 16 MiB limit
  /// per packet.
  void SetAudioConsumer(std::function<void(const VideoAudioPacket&)>);
  /// Return the current frame rate in frames per second, or zero if unknown.
  [[nodiscard]] double frames_per_second() const noexcept;
  /// Return the declared number of video frames, or zero if unavailable.
  [[nodiscard]] std::uint64_t frame_count() const noexcept;

private:
  /// Construct with explicit context operations for controlling CUDA selection and retirement.
  VideoFileSource(const std::filesystem::path&, VideoFrameCapacity, int device,
                  std::uintptr_t stream, std::stop_token,
                  std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner> retirement,
                  decltype(&cudaStreamSynchronize) settle,
                  mmltk::frameworks::gpu::CudaContextApi context_api);

  /// Derives byte and decoder limits from a single checked pixel budget.
  struct StorageLimits final {
    /// Reject zero capacity or overflow in planar, packed, page-rounded or replacement storage.
    explicit StorageLimits(VideoFrameCapacity);
    /// Return the pixel count for positive dimensions within capacity and representable RGB row
    /// width.
    [[nodiscard]] std::size_t Pixels(int width, int height) const;
    /// Scales the decoder's admission ceiling for positive stride alignment with signed saturation
    /// while retaining independent logical pixel limits.
    [[nodiscard]] std::int64_t DecoderPixels(int stride_alignment) const;
    /// Checks known axes against capacity during probing, treating an unknown zero dimension as one
    /// pixel.
    void Declared(int width, int height) const;
    /// Maximum admitted image area in pixels.
    std::size_t maximum_pixels;
    /// Byte budget for three full-resolution floating-point planes.
    std::size_t chw_bytes;
    /// Byte budget for an unpadded three-channel image.
    std::size_t rgb_bytes;
    /// Page-rounded host staging capacity in bytes.
    std::size_t pinned_bytes;
    /// Conservative byte bound including overlapping allocations during storage replacement.
    std::size_t owned_bytes;
  };

  /// FFmpeg logging callback receiving a severity, format string and argument list.
  using LogCallback = void (*)(void*, int, const char*, va_list);
  /// Sets process-wide FFmpeg logging before codecs open, using the supplied callback or video
  /// logger when diagnostics are enabled.
  static void ConfigureLogging(LogCallback = nullptr);
  struct State;
  struct Owner;
  /// Owns context-bound decoder state and its reserved terminal retirement slot.
  std::unique_ptr<Owner> owner_;
  friend struct test_support::VideoFileSourceTestAccess;
};
}  // namespace mmltk::backend::media::video
