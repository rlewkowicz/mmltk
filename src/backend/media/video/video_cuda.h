#pragma once
/// FFmpeg’s codec context referenced by the CUDA device attachment helper.
struct AVCodecContext;
struct AVFrame;

/// Decodes, converts and encodes video while retaining source timing and audio.
namespace mmltk::backend::media::video {
struct VideoColorConversion;
/// Selects source-specific color matrix handling for decoder output.
enum class VideoColorSource {
  /// Honor recognized file matrices and default unspecified color to BT.601.
  File,
  /// Use BT.709 for unspecified phone color and BT.601 for FCC or SMPTE 240M.
  Phone
};
/// Attach an FFmpeg CUDA device using the current context and return the library status.
[[nodiscard]] int attach_cuda_device(AVCodecContext& codec, int device);
/// Apply decoder sample range and matrix metadata with defaults chosen for the source.
void apply_frame_color(VideoColorConversion& conversion, const AVFrame& frame,
                       VideoColorSource source) noexcept;
}  // namespace mmltk::backend::media::video
