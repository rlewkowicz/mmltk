#pragma once
#include <algorithm>
#include <cstdint>
#include <expected>
#include <cstddef>
#include <cuda_runtime_api.h>
#include "frameworks/gpu/cuda/cuda_error.h"
#include <ranges>
#include <stdexcept>
#include "frameworks/gpu/cuda/cuda_launch.cuh"
#include "upscale_execution.h"
#include "image_upscaler_cuda.h"

namespace mmltk::backend::imaging::upscale::image_upscaler_cuda {
/// Enumerate crop-relative tile cores lazily in row order, rejecting halos of 128 pixels or more.
[[nodiscard]] inline auto request_tiles(const ImageUpscalerRequest& request, std::uint32_t halo) {
  if (halo >= kImageUpscalerInputExtent / 2U)
    throw std::invalid_argument("Upscale tile halo leaves no core");
  const auto extent = kImageUpscalerInputExtent - halo * 2U;
  const auto width = request.crop_width, height = request.crop_height;
  const auto columns = frameworks::gpu::launch::ceil_div(width, extent);
  const auto rows = frameworks::gpu::launch::ceil_div(height, extent);
  return std::views::iota(std::uint64_t{0}, std::uint64_t{columns} * rows) |
         std::views::transform([=](std::uint64_t index) {
           const auto x = static_cast<std::uint32_t>(index % columns) * extent;
           const auto y = static_cast<std::uint32_t>(index / columns) * extent;
           return Tile{x, y, std::min(extent, width - x), std::min(extent, height - y)};
         });
}

/// Bundle one inference callback with the stream and tile buffers it uses.
template <class Infer>
struct TileLane final {
  /// Borrowed writable device planes filled by tile preparation.
  float* input;
  /// Borrowed device planes read after inference to stitch the enlarged core.
  const float* output;
  /// Stream ordering the lane's preparation, inference and composition.
  cudaStream_t stream;
  /// Submit inference on this lane and report whether the caller may enqueue stitching.
  Infer infer;
};
/// Identify the last tile boundary reached when a request lost admission.
enum class TileCancellation : std::uint8_t {
  /// Stop before selecting a lane or preparing the next tile.
  BeforePreparation,
  /// Stop after queuing the input tile but before inference.
  Preparation,
  /// Stop during or after inference before composing the current tile.
  Inference
};

/// Enqueue each tile's preparation, inference and stitching, returning the submitted count or
/// cancellation stage and throwing on launch errors.
template <class Descriptor, class Select>
[[nodiscard]] std::expected<std::size_t, TileCancellation> submit_request_tiles(
    const ImageUpscalerRequest& request, std::uint32_t width, std::uint32_t height,
    const Descriptor& model, const ImageUpscalerExecutionCheckpoint& checkpoint,
    const char* prepare, const char* compose, Select select) {
  const bool lookup = model.kind == ImageUpscalerKind::ShiftLUT;
  std::size_t dispatch = 0U;
  for (const auto tile : request_tiles(request, model.halo)) {
    if (!request.current())
      return std::unexpected(TileCancellation::BeforePreparation);
    auto lane = select(dispatch++);
    prepare_tile(request.source, request.crop_x, request.crop_y, request.crop_width,
                 request.crop_height, tile, lookup, model.halo, lane.input, lane.stream);
    frameworks::gpu::ensure_cuda_ok(cudaPeekAtLastError(), prepare);
    if (!image_upscaler_admitted(checkpoint, ImageUpscalerExecutionStage::TilePrepared,
                                 request.current))
      return std::unexpected(TileCancellation::Preparation);
    if (lane.infer() == ImageUpscalerOutcome::Cancelled ||
        !image_upscaler_admitted(checkpoint, ImageUpscalerExecutionStage::TileInferred,
                                 request.current))
      return std::unexpected(TileCancellation::Inference);
    stitch_tile(lane.output, tile, lookup, model.halo, request.target_pixels, request.target_pitch,
                width, height, lane.stream);
    frameworks::gpu::ensure_cuda_ok(cudaPeekAtLastError(), compose);
    if (checkpoint)
      checkpoint(ImageUpscalerExecutionStage::TileStitched);
  }
  return dispatch;
}
}  // namespace mmltk::backend::imaging::upscale::image_upscaler_cuda
