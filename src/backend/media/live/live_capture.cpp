#include "detail/live_region.h"
#include "src/common/types/generation.h"
#include <algorithm>
#include <concepts>
#include <stdexcept>
#include <cstdint>
namespace mmltk::backend::media::live {
LiveCaptureFacts LiveCaptureFacts::initial(LiveSource source) {
 constexpr auto mode = [](LiveSource value) constexpr {
  switch (value) {
   case LiveSource::Screen: return LiveCaptureMode::Selecting;
   case LiveSource::VideoDevice: return LiveCaptureMode::WaitingForSource;
  }
  throw "Declare the initial capture mode of this Live source";
 };
 static_assert([mode] {
  for (const auto entry : frameworks::reflection::enum_entries<LiveSource>()) static_cast<void>(mode(entry.value));
  return true;
 }());
 for (const auto entry : frameworks::reflection::enum_entries<LiveSource>()) {
  if (source == entry.value) return {.source = source, .mode = mode(entry.value)};
 }
 throw std::invalid_argument("Invalid Live source");
}
capture::Status LiveCaptureFacts::check(const LiveCropCommand& command) const {
 return std::visit([this]<class T>(const T& value) -> capture::Status {
  if constexpr (std::same_as<T, LiveCrop>) {
   const auto& area = value.region;
   if (mode != LiveCaptureMode::Editing || identity != value.identity || !area.fits_within(source_extent) || area.width > maximum_crop.width || area.height > maximum_crop.height)
    return {capture::StatusCode::kInvalidArgument, "Live crop is stale or outside the admitted bounds"};
  } else if constexpr (std::same_as<T, BeginLiveCrop>) {
   if (mode != LiveCaptureMode::Processing) return {capture::StatusCode::kNotReady, "Live crop editor cannot open in the current capture state"};
  } else if constexpr (std::same_as<T, UndoLiveCrop>) {
   if (mode != LiveCaptureMode::Processing || identity != value.identity || !previous_crop) return {capture::StatusCode::kNotReady, "No previous crop is available for this source"};
  } else
   static_assert(std::same_as<T, CancelLiveCrop>);
  return {};
 }, command);
}
bool LiveRegion::observe(const capture::ScreenGeometry& source) {
 if (!source.identity.valid() || !source.width() || !source.height()) return false;
 const bool replacement = !mapping_ || mapping_->identity.session != source.identity.session;
 if (!replacement && mapping_->visible == source.visible && mapping_->transform == source.transform) return false;
 update(source.identity.session, {source.width(), source.height()});
 mapping_ = source;
 return true;
}
bool LiveRegion::observe(capture::CaptureSessionIdentity identity, VisualExtent bounds) {
 if (!identity.valid() || !bounds.valid() || (facts_.identity.session == identity.session && facts_.source_extent == bounds)) return false;
 update(identity.session, bounds);
 return true;
}
void LiveRegion::update(std::uint64_t session, VisualExtent bounds) {
 const VisualExtent maximum{std::min(bounds.width, capacity_.width), std::min(bounds.height, capacity_.height)};
 const auto width = std::min(preferred_.width, maximum.width);
 const auto height = std::min(preferred_.height, maximum.height);
 const VisualRegion centered{(bounds.width - width) / 2, (bounds.height - height) / 2, width, height};
 if (facts_.identity.session != session) {
  facts_.identity = {session, 1};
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
 facts_.previous_crop.reset();
}
capture::Status LiveRegion::edit(const LiveCropCommand& command) {
 if (auto status = facts_.check(command); !status.ok()) return status;
 std::visit([this]<class T>(const T& value) {
  if constexpr (std::same_as<T, BeginLiveCrop>) {
   facts_.mode = LiveCaptureMode::Editing;
  } else if constexpr (std::same_as<T, LiveCrop>) {
   if (facts_.committed != value.region) facts_.previous_crop = facts_.committed;
   facts_.committed = value.region;
   facts_.mode = LiveCaptureMode::Processing;
  } else if constexpr (std::same_as<T, UndoLiveCrop>) {
   facts_.committed = *facts_.previous_crop;
   facts_.previous_crop.reset();
  } else {
   static_assert(std::same_as<T, CancelLiveCrop>);
   if (facts_.identity.session)
    facts_.mode = LiveCaptureMode::Processing;
   else
    initial_edit_ = false;
  }
 }, command);
 return {};
}
LiveOutputGeometry LiveRegion::output() const noexcept {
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
