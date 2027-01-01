#include "rendered_sample.h"
#include "backend/imaging/raster/class_palette.h"
#include <cmath>
#include <limits>
#include <stdexcept>
#include <utility>

namespace mmltk::controller::detail {
/// Provides image runtime and product borrowing for sample rendering.
namespace gpu = mmltk::frameworks::gpu;
/// Supplies caption drawing and encoded image output.
namespace raster = mmltk::backend::imaging::raster;

void RenderedSample::EnsureReceiver(const gpu::DeviceContext& context) {
  if (runtime_)
    return;
  const auto& execution = *context.execution();
  runtime_ = std::make_unique<gpu::SystemImageRuntime>(
      gpu::SystemImageRuntimeConfig{.device = context.device(),
                                    .output_layout = gpu::ImageProductLayout::CleanAndSemantic,
                                    .numa_node = execution.placement.numa_node,
                                    .execution = execution,
                                    .adopted_context = context});
}

void RenderedSample::BindContext() {
  runtime_->BindContext();
}

void RenderedSample::EnsureRaster(const gpu::DeviceContext& context,
                                  const Writer::PngEncoder* encoder) {
  if (!captions_)
    captions_ = std::make_unique<raster::CaptionRaster>(context);
  if (encoder && !writer_)
    writer_ = std::make_unique<Writer>(context, *encoder);
}

void RenderedSample::Prepare(std::span<const std::string> names) {
  captions_->Prepare(names);
}

std::array<std::uint8_t, 3> RenderedSample::Color(int category, int classes, bool ground_truth) {
  std::array<std::uint8_t, 3> color{};
  raster::color::class_color(category, classes, color[0], color[1], color[2]);
  if (ground_truth)
    for (auto& channel : color)
      channel = 255U - channel;
  return color;
}

raster::NamedCaption RenderedSample::Caption(const backend::models::rfdetr::Prediction& prediction,
                                             int classes, std::uint32_t name, bool ground_truth,
                                             const char* coordinate_error,
                                             std::string_view suffix) {
  const auto coordinate = [coordinate_error](double position) {
    if (!std::isfinite(position) || position < std::numeric_limits<int>::min() ||
        position > std::numeric_limits<int>::max())
      throw std::invalid_argument(coordinate_error);
    return static_cast<int>(std::floor(position));
  };
  const int x = coordinate(prediction.bbox_xyxy[0]), y = coordinate(prediction.bbox_xyxy[1]);
  constexpr int height = raster::kNativeCaptionHeight;
  return {name, x, y > height ? y - height : 0,
          Color(prediction.class_reference, classes, ground_truth), suffix};
}

gpu::BorrowedImageProductReadView RenderedSample::Draw(
    const std::shared_ptr<const PredictionPreviewFrame>& raw, VisualExtent extent,
    PredictionPreviewComposition::Options options) {
  auto candidate = runtime_->AcquireOutput();
  const std::array regions{
    PredictionPreviewComposition::Region{raw, {0U, 0U, extent.width, extent.height}}};
  PredictionPreviewComposition::Draw(*runtime_, candidate, extent, regions, options, nullptr,
                                     [&](auto clean, auto semantic, auto stream) {
                                       raster::CaptionRaster::Composite(clean, semantic, stream);
                                       captions_->Draw(clean, labels, stream);
                                     });
  static_cast<void>(runtime_->CommitOutput(std::move(candidate)));
  return runtime_->Borrow();
}

std::filesystem::path RenderedSample::IndexedPath(const std::filesystem::path& directory,
                                                  std::uint64_t index) {
  return directory / ("sample-" + std::to_string(index) + ".png");
}

void RenderedSample::Write(gpu::BorrowedImageProductReadView image,
                           const std::filesystem::path& path) {
  writer_->Write(std::move(image), path);
}

std::filesystem::path RenderedSample::Flush() {
  return writer_ ? writer_->Flush() : std::filesystem::path{};
}
}  // namespace mmltk::controller::detail
