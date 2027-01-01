#pragma once
#include <cstdint>
#include <filesystem>
#include <memory>
#include <functional>
#include <cstddef>
#include "video_media.h"
#include "frameworks/gpu/image/image_types.h"

namespace mmltk::backend::media::video {
/// Synchronous Matroska writer for annotated device frames and retained source audio. Each call
/// settles the borrowed device read before returning. The writer owns encoder and mux packets.
class VideoFileSink final {
public:
  /// Overrides file writes with borrowed bytes and a descriptor, returning the count written or a
  /// negative value with errno on failure.
  using FileWrite = std::function<std::ptrdiff_t(int, const void*, std::size_t)>;
  /// Requires distinct unused paths and admitted Matroska-compatible metadata, trying software
  /// encoding if hardware setup fails or software is requested.
  VideoFileSink(const std::filesystem::path& partial, const std::filesystem::path& completed,
                const VideoMediaInfo&, int device, bool software_only = false, FileWrite = {});
  /// Close outstanding file resources without publishing or deleting the partial output.
  ~VideoFileSink();
  /// Prevent duplicate ownership of a live encoder and output file.
  VideoFileSink(const VideoFileSink&) = delete;
  /// Disallow copying a sink’s pending packets and publication state.
  VideoFileSink& operator=(const VideoFileSink&) = delete;
  /// Encodes matching device RGBA, settling the stream read before success and rejecting timestamps
  /// that fail to advance or lack a usable rate fallback.
  void Write(mmltk::frameworks::gpu::ImagePlaneView, VideoTiming, std::uintptr_t stream);
  /// Remux a declared audio track, rejecting packets over 16 MiB, missing timestamps or regressing
  /// decode time.
  void Audio(const VideoAudioPacket&);
  /// Drain and close once, then rename the partial file to its completed destination.
  void Complete();
  /// Finish an open file at its partial path, doing nothing if it is already closed.
  void ClosePartial();

private:
  struct State;
  /// Owns the encoder, stream metadata, buffered packet timing and output descriptor.
  std::unique_ptr<State> state_;
};
}  // namespace mmltk::backend::media::video
