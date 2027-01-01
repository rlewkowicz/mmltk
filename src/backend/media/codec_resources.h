#pragma once
#include <memory>
#include <stdexcept>
#include <string>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
}

/// Acquires, converts and exchanges visual media with camera, desktop, phone and video consumers.
namespace mmltk::backend::media {
/// Lifetime management for reusable FFmpeg codec and frame resources.
namespace codec {
/// Adapts a pointer-clearing FFmpeg release routine for unique ownership.
template <class T, void (*Release)(T**)>
struct Free {
  /// Pass a local copy of the sole owned pointer to the release routine.
  void operator()(T* value) const noexcept { Release(&value); }
};
/// Exclusive FFmpeg resource handle with its matching cleanup operation.
template <class T, void (*Release)(T**)>
using Owned = std::unique_ptr<T, Free<T, Release>>;
/// Owns an allocated codec context until codec work ends.
using Context = Owned<AVCodecContext, avcodec_free_context>;
/// Owns a reusable FFmpeg frame and releases its references on destruction.
using Frame = Owned<AVFrame, av_frame_free>;
/// Owns a packet structure and any encoded data it still references.
using Packet = Owned<AVPacket, av_packet_free>;

/// Groups a codec context with reusable buffers, destroying both buffers before the context. The
/// caller checks allocation results.
struct Resources final {
  /// Context allocated for the selected codec, possibly null on allocation failure.
  Context context;
  /// Reusable frame allocated independently of the codec context.
  Frame frame{av_frame_alloc()};
  /// Reusable packet allocated independently of the frame.
  Packet packet{av_packet_alloc()};

  /// Allocate resources for a known codec, requiring the caller to check each handle before use.
  explicit Resources(const AVCodec* selected) { context.reset(avcodec_alloc_context3(selected)); }
};
}  // namespace codec

/// Throw an operation-specific runtime error for negative FFmpeg results and accept nonnegative
/// returns.
inline void require_media(int result, const char* operation) {
  if (result >= 0)
    return;
  char message[AV_ERROR_MAX_STRING_SIZE]{};
  av_strerror(result, message, sizeof(message));
  throw std::runtime_error(std::string(operation) + ": " + message);
}
}  // namespace mmltk::backend::media
