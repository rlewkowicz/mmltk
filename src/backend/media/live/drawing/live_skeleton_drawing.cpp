#include "live_skeleton_drawing.h"
#include "live_decision.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include <algorithm>
#include <cstring>
#include <utility>
#include <ranges>
#include <span>
#include <functional>
import mmltk.backend.imaging.raster;

namespace mmltk::backend::media::live {
/// Provides CUDA status checking and plane access for skeleton projection.
namespace gpu = frameworks::gpu;
/// Supplies projected skeleton packing and overlay rendering operations.
namespace raster = imaging::raster;

void LiveSkeletonDrawing::Prepare(const LiveAnalysisProduct& product, LiveDisplaySettings display,
                                  cudaStream_t stream) {
  const auto& source = product.completion();
  const auto& decisions = product.decisions();
  if (source && prepared_.SameSource(source) && display_.skeletons == display.skeletons &&
      display_.uncertainty == display.uncertainty) {
    if (decisions && prepared_.SameDecisions(decisions))
      return;
    if (decisions && std::ranges::equal(displayed_, decisions->candidates, {}, std::identity{},
                                        &LiveDecision::display)) {
      const auto clip = decisions->Clip();
      const auto packed = std::span{words_}.subspan(clip_offset_);
      if (words_.empty() ||
          (packed.size() == clip.size() * 4 &&
           std::ranges::equal(clip, packed | std::views::chunk(4), [](const auto& r, auto xywh) {
             return r.x == xywh[0] && r.y == xywh[1] && r.width == xywh[2] && r.height == xywh[3];
           }))) {
        prepared_.decisions = decisions;
        return;
      }
    }
  }
  prepared_ = {};
  displayed_.clear();
  if (decisions) {
    displayed_.reserve(decisions->candidates.size());
    for (const auto& d : decisions->candidates)
      displayed_.push_back(d.display);
  }
  words_.clear();
  skeletons_.clear();
  std::size_t offset{};
  for (const auto& region : product.regions()) {
    const auto first = std::exchange(offset, offset + region.count);
    if (!region.keypoints_available || !region.class_catalog ||
        region.class_domain != mmltk::backend::data::catalog::ClassReferenceDomain::Foreground)
      continue;
    for (std::size_t instance = 0; instance < region.count; ++instance) {
      const auto category = region.class_references[instance];
      if (category < 0 || static_cast<std::size_t>(category) >= region.class_catalog->size())
        throw std::invalid_argument("Live skeleton class exceeds catalog");
      const auto& schema = region.class_catalog->keypoints(category);
      if (schema.names.empty())
        continue;
      if (region.keypoint_counts[instance] != static_cast<std::int32_t>(schema.names.size()))
        throw std::invalid_argument("Live skeleton count disagrees with schema");
      if (product.decisions() ? !product.decisions()->candidates.at(first + instance).display
                              : region.confidences[instance] < display.confidence)
        continue;
      auto skeleton = raster::append_skeleton_projection(words_, schema, [&](std::size_t joint) {
        const auto& point = region.keypoints[instance * region.keypoint_capacity + joint];
        return raster::SkeletonSample{
          point.x, point.y, point.confidence,
          display.uncertainty
              ? std::array<float, 3>{point.covariance_xx, point.covariance_xy, point.covariance_yy}
              : std::array<float, 3>{}};
      });
      skeleton.color = region.colors_rgb[instance];
      skeletons_.push_back(skeleton);
    }
  }
  clip_offset_ = words_.size();
  if (!words_.empty()) {
    if (product.decisions())
      for (const auto r : product.decisions()->Clip())
        words_.insert(words_.end(), {r.x, r.y, r.width, r.height});
    const auto bytes = words_.size() * sizeof(std::uint32_t);
    if (!geometry_.Pinned().try_ensure_settled_bytes(bytes))
      throw std::length_error("Live skeletons exceed pinned display capacity");
    const auto result = geometry_.PrepareDevice(bytes);
    if (result.allocation_failed() && result.failure == cudaErrorMemoryAllocation)
      throw std::length_error("Live skeletons exceed GPU display capacity");
    gpu::ensure_cuda_ok(result.failure, result.allocation_failed()
                                            ? "allocate Live skeleton storage"
                                            : "replace Live skeleton storage");
    std::memcpy(geometry_.Host<std::uint32_t>(), words_.data(), bytes);
    gpu::ensure_cuda_ok(geometry_.Enqueue(bytes, stream), "upload Live skeletons");
  }
  prepared_ = {source, decisions};
  display_ = display;
}

bool LiveSkeletonDrawing::Draw(const gpu::ImagePlaneView semantic,
                               const std::uintptr_t stream_value,
                               const LiveAnalysisProduct& product, LiveDisplaySettings display) {
  if (semantic.data == 0U || !(display.skeletons || display.uncertainty) ||
      std::ranges::none_of(product.regions(), &LiveAnalysisRegion::keypoints_available))
    return false;
  const auto stream = reinterpret_cast<cudaStream_t>(stream_value);
  Prepare(product, display, stream);
  if (words_.empty())
    return false;
  raster::MutableBytes target{
    reinterpret_cast<std::uint8_t*>(semantic.data), semantic.descriptor.pitch_bytes,
    static_cast<int>(semantic.descriptor.width), static_cast<int>(semantic.descriptor.height)};
  for (const auto& skeleton : skeletons_)
    gpu::ensure_cuda_ok(static_cast<cudaError_t>(raster::raster_projected_skeleton(
                            target, geometry_.Device<const std::uint32_t>(), skeleton, {stream},
                            display.skeletons, display.uncertainty, false,
                            {geometry_.Device<const std::uint32_t>() + clip_offset_,
                             static_cast<std::uint32_t>((words_.size() - clip_offset_) / 4)})),
                        "render Live skeletons");
  return true;
}

bool LiveSkeletonDrawing::Release() noexcept {
  const auto device = geometry_.ReleaseDevice();
  const auto host = geometry_.ReleaseHost();
  return device == cudaSuccess && host == cudaSuccess;
}
}  // namespace mmltk::backend::media::live
