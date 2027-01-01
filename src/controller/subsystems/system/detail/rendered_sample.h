#pragma once
#include "controller/subsystems/system/prediction/detail/prediction_preview.h"
#include "backend/imaging/raster/caption/caption_raster.h"
#include "backend/imaging/raster/rendered_image_writer.h"
#include "frameworks/gpu/runtime/system_image_runtime.h"
#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace mmltk::controller::detail {
/// Reuses a sample receiver whose previous borrow must settle before the next draw.
class RenderedSample final {
public:
  /// Encodes completed rendered products into image files.
  using Writer = backend::imaging::raster::RenderedImageWriter;
  /// Creates a two-plane receiver once using the supplied context and execution placement.
  void EnsureReceiver(const frameworks::gpu::DeviceContext&);
  /// Creates caption storage and optionally installs a PNG writer on first use.
  void EnsureRaster(const frameworks::gpu::DeviceContext&, const Writer::PngEncoder*);
  /// Prepares the caption raster with the supplied class names.
  void Prepare(std::span<const std::string>);

  /// Reports whether caption drawing resources have been allocated.
  [[nodiscard]] bool HasRaster() const noexcept { return bool(captions_); }

  /// Makes the sample receiver's CUDA context current on the caller.
  void BindContext();
  /// Returns class RGB bytes, inverting each channel for ground truth.
  [[nodiscard]] static std::array<std::uint8_t, 3> Color(int category, int classes,
                                                         bool ground_truth);
  /// Floors the box origin and places the caption above it, clamping its top to zero. Nonfinite or
  /// out-of-range coordinates throw.
  [[nodiscard]] static backend::imaging::raster::NamedCaption Caption(
      const backend::models::rfdetr::Prediction&, int classes, std::uint32_t name,
      bool ground_truth, const char* coordinate_error, std::string_view suffix = {});
  /// Collects named captions composited during the next sample draw.
  std::vector<backend::imaging::raster::NamedCaption> labels;
  /// Requires receiver and caption resources. Composites labels over one preview and borrows the
  /// committed image.
  [[nodiscard]] frameworks::gpu::BorrowedImageProductReadView Draw(
      const std::shared_ptr<const PredictionPreviewFrame>&, VisualExtent,
      PredictionPreviewComposition::Options);
  /// Forms a sample-N.png path in the requested directory.
  [[nodiscard]] static std::filesystem::path IndexedPath(const std::filesystem::path& directory,
                                                         std::uint64_t index);
  /// Transfers a rendered borrow to the configured writer for the requested path.
  void Write(frameworks::gpu::BorrowedImageProductReadView, const std::filesystem::path&);
  /// Drains queued image writing or returns an empty path without a writer.
  [[nodiscard]] std::filesystem::path Flush();

private:
  /// Owns the receiver and reusable output allocations.
  std::unique_ptr<frameworks::gpu::SystemImageRuntime> runtime_;
  /// Retains prepared glyph and caption resources across samples.
  std::unique_ptr<backend::imaging::raster::CaptionRaster> captions_;
  /// Keeps optional PNG output and pending image work alive through flushing.
  std::unique_ptr<Writer> writer_;
};
}  // namespace mmltk::controller::detail
