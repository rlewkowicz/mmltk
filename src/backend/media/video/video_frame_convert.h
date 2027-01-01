#pragma once
#include "frameworks/gpu/image/image_geometry.h"
#include <cstddef>
#include <cstdint>
#include <cuda_runtime_api.h>

namespace mmltk::backend::media::video {
/// Describes how to sample a single component from packed or planar device memory.
struct VideoPlane final {
  /// Borrowed device pointer kept valid until the conversion stream finishes reading.
  const std::uint8_t* data = nullptr;
  /// Byte distance between adjacent component rows.
  std::size_t pitch = 0U;
  /// Byte distance between consecutive component samples within a row.
  int step = 1;
  /// Byte displacement to this component within an interleaved sample.
  int offset = 0;
  /// Number of low bits to discard before normalization.
  int shift = 0;
  /// Number of significant bits used to normalize the component.
  int depth = 8;
};

/// Describes the source channels, sampling window and orientation for GPU conversion.
struct VideoColorConversion final {
  /// Red and blue luma weights used to reconstruct RGB from YCbCr.
  struct Matrix {
    /// Red contribution to matrix luma.
    float kr;
    /// Blue contribution to matrix luma.
    float kb;
  };

  /// BT.601 weights used as the default YCbCr conversion.
  static constexpr Matrix bt601{0.299F, 0.114F};
  /// BT.709 luma coefficients for high-definition video.
  static constexpr Matrix bt709{0.2126F, 0.0722F};
  /// BT.2020 nonconstant-luminance conversion weights.
  static constexpr Matrix bt2020{0.2627F, 0.0593F};
  /// FCC coefficients available for file color metadata.
  static constexpr Matrix fcc{0.30F, 0.11F};
  /// SMPTE 240M coefficients used for corresponding file streams.
  static constexpr Matrix smpte240m{0.212F, 0.087F};
  /// Three component views in RGB or luma, blue-difference and red-difference order.
  VideoPlane planes[3]{};
  /// Horizontal source window origin in full-resolution pixels.
  unsigned source_x = 0U;
  /// Vertical source window origin in full-resolution pixels.
  unsigned source_y = 0U;
  /// Optional source width in pixels for nearest-neighbor packed output scaling.
  unsigned source_width = 0U;
  /// Optional source height in pixels, enabling scaling together with a nonzero window width.
  unsigned source_height = 0U;
  /// Clockwise quarter turns from zero through three applied after sampling.
  unsigned clockwise_quarters = 0U;
  /// Horizontal chroma subsampling expressed as a coordinate right shift.
  int chroma_x = 1;
  /// Vertical chroma subsampling expressed as a coordinate right shift.
  int chroma_y = 1;
  /// Read components directly as RGB when set, bypassing the YCbCr matrix.
  bool rgb = false;
  /// Use full-range YCbCr levels instead of limited video range.
  bool full_range = false;
  /// Active red luma coefficient, initially the BT.601 value.
  float kr = bt601.kr;
  /// Active blue luma coefficient, initially the BT.601 value.
  float kb = bt601.kb;
  /// Channel order for packed byte output, defaulting to BGR.
  frameworks::gpu::SourceChannels order = frameworks::gpu::SourceChannels::Bgr;

  /// Replace both luma coefficients without modifying sampling or range.
  constexpr void set_matrix(Matrix matrix) noexcept {
    kr = matrix.kr;
    kb = matrix.kb;
  }

  /// Borrow eight-bit NV12 luma and interleaved UV planes with independent byte pitches and
  /// half-resolution chroma on each axis.
  constexpr void assign_nv12(const std::uint8_t* y, std::size_t y_pitch, const std::uint8_t* uv,
                             std::size_t uv_pitch) noexcept {
    rgb = false;
    chroma_x = chroma_y = 1;
    planes[0] = {y, y_pitch};
    planes[1] = {uv, uv_pitch, 2};
    planes[2] = {uv, uv_pitch, 2, 1};
  }

  /// Map a pitched RGB24 or BGR24 device buffer to three logical RGB component views.
  template <frameworks::gpu::SourceChannels Channels>
  constexpr void assign_packed(const std::uint8_t* data, std::size_t pitch) noexcept {
    static_assert(Channels == frameworks::gpu::SourceChannels::Rgb ||
                  Channels == frameworks::gpu::SourceChannels::Bgr);
    rgb = true;
    chroma_x = chroma_y = 0;
    for (int i = 0; i < 3; ++i)
      planes[i] = {data, pitch, 3, Channels == frameworks::gpu::SourceChannels::Bgr ? 2 - i : i};
  }
};

/// Enqueues conversion to three contiguous unit-range RGB float planes, returning CUDA launch
/// status and requiring all buffers through stream completion.
[[nodiscard]] int convert_video_chw(VideoColorConversion, std::uint32_t width, std::uint32_t height,
                                    float* target, cudaStream_t stream) noexcept;
/// Enqueues optional scaling and rotation on borrowed buffers, rejecting null output, zero
/// dimensions, invalid channel order or pitch below three bytes per rotated pixel.
[[nodiscard]] int convert_video_packed(VideoColorConversion, std::uint32_t width,
                                       std::uint32_t height, std::uint8_t* target,
                                       std::size_t pitch, cudaStream_t stream) noexcept;
}  // namespace mmltk::backend::media::video

namespace mmltk::backend::media::video {
/// Enqueues limited-range BT.709 NV12 conversion from pitched RGBA, replicating edge pixels into
/// even-padded destinations retained through stream completion.
[[nodiscard]] int convert_video_nv12(const std::uint8_t* rgba, std::size_t pitch, unsigned width,
                                     unsigned height, std::uint8_t* y, std::size_t y_pitch,
                                     std::uint8_t* uv, std::size_t uv_pitch,
                                     cudaStream_t stream) noexcept;
}  // namespace mmltk::backend::media::video
