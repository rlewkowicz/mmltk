// SPDX-License-Identifier: MIT
// Öztireli/Gross (2015) perceptual downscaling; provenance in perceptual_downscale_math.h.
#pragma once
#include "common/types/workspace_buffer.h"
#include <span>
#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>
#include "backend/imaging/resample/image_resize.h"
#include "perceptual_downscale_math.h"

/// Share perceptual filtering math across CPU and GPU implementations of Öztireli and Gross
/// downscaling.
namespace mmltk::backend::imaging::resample::perceptual {
/// Copy active rows between validated identical geometries, skipping exact aliases and preserving
/// padding.
void copy_identity(RgbConstImageView source, RgbMutableImageView destination);

/// Share a read-only CPU projection of the scalar transfer curve independently of image and CUDA
/// storage.
struct CpuTransferTable {
  /// Divide the linear unit interval into 4096 equal ranges to bound quantization work.
  static constexpr unsigned bucket_count = 4096;
  /// Decoded linear-light boundary for each of the 256 sRGB codes.
  TransferTable thresholds;
  /// Starting code at each bucket's lower edge plus the endpoint for one.
  std::array<std::uint32_t, bucket_count + 1> base_code;
};

/// Retain axis footprints and rolling rows between synchronous CPU reductions.
class CpuDownscaler final {
public:
  /// Acquire the shared transfer lookup, which rejects inconsistent threshold spacing.
  CpuDownscaler();
  /// Count 64-byte-aligned scratch regions for the output dimensions and optional coverage,
  /// checking overflow.
  [[nodiscard]] static std::size_t workspace_bytes(std::uint32_t width, std::uint32_t height,
                                                   bool alpha);
  /// Borrow scratch for subsequent work, rejecting insufficient capacity or misalignment to 64
  /// bytes.
  void bind(std::uint32_t width, std::uint32_t height, bool alpha, std::span<std::byte>);
  /// Sum current buffer capacities in bytes excluding alignment gaps and the shared transfer table.
  [[nodiscard]] std::size_t retained_bytes() const noexcept;
  /// Validate equal-format views, copying unchanged geometry and filtering smaller targets.
  void run(RgbConstImageView source, RgbMutableImageView destination);
  /// Filter RGB8 into byte-quantized unit sRGB float planes even when dimensions match.
  void run_quantized_planar(RgbConstImageView source, RgbMutableImageView destination);

private:
  friend class mmltk::backend::imaging::resample::RgbImageResizer;
  friend struct CpuDownscalerTestAccess;
  /// Validate the views and perceptual path, then dispatch once per image by format and footprint
  /// type.
  void run_selected(RgbConstImageView, RgbMutableImageView, RgbResizePath,
                    bool quantized_planar = false, RgbResizeWork* observed = nullptr);
  /// Convert exactly eight linear floats to eight sRGB bytes using the CPU lookup.
  void quantize_block(const float*, std::uint8_t*) const;
  /// Select a one-shot allocation failure during preparation on this instance only.
  enum class PreparationStep : std::uint8_t {
    /// Leave preparation uninterrupted.
    None,
    /// Inject failure before sizing the output column footprints.
    HorizontalAxis,
    /// Inject failure before sizing the output row footprints.
    VerticalAxis,
    /// Interrupt preparation before reserving the first moment row.
    FirstMoment,
    /// Interrupt preparation before reserving the second moment row.
    SecondMoment,
    /// Interrupt preparation before sizing the first patch coefficient row.
    FirstCoefficient,
    /// Interrupt preparation before sizing the second patch coefficient row.
    SecondCoefficient,
    /// Interrupt RGBA preparation before sizing the first coverage row.
    FirstAlpha,
    /// Interrupt RGBA preparation before sizing the second coverage row.
    SecondAlpha
  };
  /// Pending injection point, consumed only when preparation reaches the selected step.
  PreparationStep fail_before_ = PreparationStep::None;
  /// Clear a matching injection request and throw an allocation failure.
  void preparation_checkpoint(PreparationStep step);
  /// Reuse capacity while preparing axes and rows, forcing a full retry after interrupted changes.
  void prepare(const RgbImageLayout& source, const RgbImageLayout& destination,
               RgbResizeWork* observed);
  /// Reconstruct output rows using two rows of statistics and edge-replicated patch coefficients.
  template <RgbPixelFormat Format, bool Integer, bool QuantizedPlanar = false>
  void execute(RgbConstImageView source, RgbMutableImageView destination);
  /// Borrow the immutable CPU transfer data for this instance's lifetime.
  const CpuTransferTable& transfer_;
  /// Whether all axes and row storage for the cached geometry are ready.
  bool prepared_ = false;
  /// Source width in pixels used to compute the cached column footprints.
  std::uint32_t source_width_ = 0;
  /// Source height in pixels used to compute the cached row footprints.
  std::uint32_t source_height_ = 0;
  /// Prepared output column count and length of each state plane.
  std::uint32_t width_ = 0;
  /// Prepared output row count used to size the vertical map.
  std::uint32_t height_ = 0;
  /// Weighted source column interval for each destination column.
  mmltk::common::types::WorkspaceBuffer<Footprint> x_;
  /// Weighted source row interval for each destination row.
  mmltk::common::types::WorkspaceBuffer<Footprint> y_;
  /// Alternating rows of three channel means and three variances.
  std::array<mmltk::common::types::WorkspaceBuffer<float>, 2> moments_;
  /// Alternating rows of per-channel patch gains and centers.
  std::array<mmltk::common::types::WorkspaceBuffer<float>, 2> coefficients_;
  /// Two rows of averaged coverage for unpremultiplying RGBA output.
  std::array<mmltk::common::types::WorkspaceBuffer<float>, 2> alpha_;
};
}  // namespace mmltk::backend::imaging::resample::perceptual
