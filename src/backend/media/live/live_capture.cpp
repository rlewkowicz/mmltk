#include "detail/live_screen_region.h"
#include "src/common/types/generation.h"
#include <algorithm>
#include <cstdint>

namespace mmltk::backend::media::live {
bool LiveCaptureFacts::admits(const LiveCrop& crop) const noexcept {
 const auto& area = crop.region;
 return mode == LiveCaptureMode::Editing && identity == crop.identity && area.valid() &&
        area.width <= maximum_crop.width && area.height <= maximum_crop.height &&
        area.width <= source_extent.width && area.height <= source_extent.height &&
        area.x <= source_extent.width - area.width && area.y <= source_extent.height - area.height;
}

bool LiveScreenRegion::observe(const capture::ScreenGeometry& source) {
 if (!source.identity.valid() || !source.width() || !source.height()) return false;
 const bool replacement = !mapping_ || mapping_->identity.session != source.identity.session;
 if (!replacement && mapping_->visible == source.visible && mapping_->transform == source.transform) return false;

 const VisualExtent bounds{source.width(), source.height()};
 const VisualExtent maximum{std::min(bounds.width, capacity_.width), std::min(bounds.height, capacity_.height)};
 const auto width = std::min(640U, maximum.width);
 const auto height = std::min(640U, maximum.height);
 const VisualRegion centered{(bounds.width - width) / 2, (bounds.height - height) / 2, width, height};
 if (replacement) {
  facts_.identity = {source.identity.session, 1};
  facts_.mode = initial_edit_ ? LiveCaptureMode::Editing : LiveCaptureMode::Processing;
  facts_.committed = centered;
 } else {
  facts_.identity.generation = common::types::advance_monotonic_identity(facts_.identity.generation);
  auto& region = facts_.committed;
  region.width = std::min(maximum.width, region.width);
  region.height = std::min(maximum.height, region.height);
  region.x = std::min(region.x, bounds.width - region.width);
  region.y = std::min(region.y, bounds.height - region.height);
 }
 facts_.source_extent = bounds;
 facts_.maximum_crop = maximum;
 facts_.default_crop = centered;
 mapping_ = source;
 return true;
}

bool LiveScreenRegion::edit(const LiveCropCommand& command) {
 if (const auto* crop = std::get_if<LiveCrop>(&command)) {
  if (!facts_.admits(*crop)) return false;
  facts_.committed = crop->region;
 } else if (std::holds_alternative<BeginLiveCrop>(command)) {
  if (facts_.mode != LiveCaptureMode::Processing) return false;
  facts_.mode = LiveCaptureMode::Editing;
  return true;
 } else if (!mapping_) {
  initial_edit_ = false;
  return true;
 }
 facts_.mode = LiveCaptureMode::Processing;
 return true;
}

LiveOutputGeometry LiveScreenRegion::output() const noexcept {
 const auto source = facts_.source_extent;
 const bool preview = facts_.mode == LiveCaptureMode::Editing;
 const auto sampled = preview ? VisualRegion{0, 0, source.width, source.height} : facts_.committed;
 VisualExtent extent{sampled.width, sampled.height};
 if (preview && (extent.width > capacity_.width || extent.height > capacity_.height)) {
  const auto scaled_width = std::uint64_t{extent.width} * capacity_.height;
  const auto scaled_height = std::uint64_t{extent.height} * capacity_.width;
  if (scaled_height <= scaled_width)
   extent = {capacity_.width, std::max(1U, static_cast<unsigned>(scaled_height / extent.width))};
  else
   extent = {std::max(1U, static_cast<unsigned>(scaled_width / extent.height)), capacity_.height};
 }
 return {extent, {facts_.source, facts_.identity, source, sampled, preview}};
}
}  // namespace mmltk::backend::media::live
