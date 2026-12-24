#include "detail/live_region.h"
#include "src/common/types/generation.h"
#include <algorithm>
#include <concepts>
#include <stdexcept>
#include <cstdint>
#include <utility>
namespace mmltk::backend::media::live {
VisualRegion live_crop_bounds(std::span<const VisualRegion> regions) {
 if (regions.empty()) throw std::invalid_argument("Live needs at least one crop");
 auto bounds = regions.front();
 for (const auto& region : regions.subspan(1)) {
  const auto right = std::max(std::uint64_t{bounds.x} + bounds.width, std::uint64_t{region.x} + region.width);
  const auto bottom = std::max(std::uint64_t{bounds.y} + bounds.height, std::uint64_t{region.y} + region.height);
  bounds.x = std::min(bounds.x, region.x);
  bounds.y = std::min(bounds.y, region.y);
  if (right - bounds.x > UINT32_MAX || bottom - bounds.y > UINT32_MAX) throw std::invalid_argument("Live crop bounds overflow");
  bounds.width = static_cast<std::uint32_t>(right - bounds.x);
  bounds.height = static_cast<std::uint32_t>(bottom - bounds.y);
 }
 return bounds;
}
std::vector<LiveCropPlacement> LiveCaptureFacts::admitted_placements() const {
 if (crop_refusal) throw std::invalid_argument(*crop_refusal);
 if (regions.empty()) throw std::invalid_argument("Live has no admitted crop layout");
 if (full_source) return {};
 std::vector<LiveCropPlacement> result;
 result.reserve(regions.size());
 for (const auto& region : regions) {
  if (!region.fits_within(source_extent)) throw std::invalid_argument("Live crop placement exceeds source");
  result.push_back(
   {static_cast<std::int32_t>(std::int64_t{region.x} - (source_extent.width - region.width) / 2), static_cast<std::int32_t>(std::int64_t{region.y} - (source_extent.height - region.height) / 2),
    {region.width, region.height}});
 }
 return result;
}
void LiveCaptureFacts::desktop_route(bool direct, bool qualifying, bool bound, std::string refusal) {
 desktop_transport = direct ? capture::DesktopTransport::DesktopVramDma : capture::DesktopTransport::PipeWire;
 qualification_run = direct && qualifying;
 route_verified = direct && bound && !qualifying;
 transport_refusal = std::move(refusal);
}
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
namespace {
capture::Status check_layout(std::span<const VisualRegion> regions, const LiveCaptureFacts& facts) {
 using capture::StatusCode;
 if (regions.size() > facts.maximum_regions) return {StatusCode::kInvalidArgument, "Too many Live crops"};
 for (auto i = regions.begin(); i != regions.end(); ++i) {
  if (!i->fits_within(facts.source_extent)) return {StatusCode::kInvalidArgument, "Live crops must be positive and fit the source"};
  for (auto j = regions.begin(); j != i; ++j)
   if (i->x < j->x + j->width && j->x < i->x + i->width && i->y < j->y + j->height && j->y < i->y + i->height) return {StatusCode::kInvalidArgument, "Live crop interiors must be disjoint"};
 }
 const auto bounds = regions.empty() ? VisualRegion{0, 0, facts.source_extent.width, facts.source_extent.height} : live_crop_bounds(regions);
 if (!bounds.valid() || bounds.width > facts.maximum_crop.width || bounds.height > facts.maximum_crop.height)
  return {StatusCode::kInvalidArgument, "Live image exceeds receiver capacity. Select a smaller crop."};
 return {};
}
capture::Status resolve_layout(std::span<const LiveCropPlacement> placements, const LiveCaptureFacts& facts, std::vector<VisualRegion>& regions) {
 const auto [width, height] = facts.source_extent;
 regions.clear();
 for (const auto& [dx, dy, size] : placements) {
  const auto x = (std::int64_t{width} - size.width) / 2 + dx;
  const auto y = (std::int64_t{height} - size.height) / 2 + dy;
  if (!size.valid() || x < 0 || y < 0 || x + size.width > width || y + size.height > height)
   return {capture::StatusCode::kInvalidArgument, "Saved Live crop falls outside the source. Correct its size or offset."};
  regions.push_back({static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y), size.width, size.height});
 }
 return check_layout(regions, facts);
}
void accept_layout(LiveCaptureFacts& facts) {
 facts.committed = live_crop_bounds(facts.regions);
 facts.crop_refusal.reset();
 facts.rejected_placements.clear();
}
}  // namespace
capture::Status LiveCaptureFacts::check(const LiveCropCommand& command) const {
 return std::visit([this]<class T>(const T& value) -> capture::Status {
  if constexpr (std::same_as<T, LiveCrop>) {
   if (mode != LiveCaptureMode::Editing || identity != value.identity) return {capture::StatusCode::kInvalidArgument, "Live crop is stale"};
   return check_layout(value.regions, *this);
  } else if constexpr (std::same_as<T, BeginLiveCrop>) {
   if (mode != LiveCaptureMode::Processing) return {capture::StatusCode::kNotReady, "Live crop editor cannot open in the current capture state"};
  } else if constexpr (std::same_as<T, UndoLiveCrop>) {
   if (mode != LiveCaptureMode::Processing || identity != value.identity || crop_refusal || !previous_crop) return {capture::StatusCode::kNotReady, "No previous crop is available for this source"};
  } else {
   static_assert(std::same_as<T, CancelLiveCrop>);
   if (crop_refusal) return {capture::StatusCode::kInvalidArgument, *crop_refusal};
  }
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
 const bool replacement = facts_.identity.session != session;
 auto requested = replacement ? placements_ : facts_.crop_refusal ? facts_.rejected_placements : facts_.admitted_placements();
 if (replacement) {
  facts_.identity = {session, 1};
  facts_.mode = initial_edit_ ? LiveCaptureMode::Editing : LiveCaptureMode::Processing;
 } else {
  facts_.identity.generation = common::types::advance_monotonic_identity(facts_.identity.generation);
 }
 facts_.source_extent = bounds;
 facts_.maximum_crop = maximum;
 facts_.default_crop = centered;
 if (!resolve_layout(placements_, facts_, facts_.default_regions)) facts_.default_regions.clear();
 facts_.previous_crop.reset();
 facts_.previous_regions.clear();
 facts_.previous_full_source = false;
 facts_.full_source = requested.empty();
 if (auto status = resolve_layout(requested, facts_, facts_.regions); !status.ok()) {
  facts_.crop_refusal = std::move(status.message);
  facts_.rejected_placements = std::move(requested);
  facts_.regions.clear();
  facts_.committed = {};
  facts_.mode = LiveCaptureMode::Editing;
  return;
 }
 if (facts_.full_source) facts_.regions.push_back({0, 0, bounds.width, bounds.height});
 accept_layout(facts_);
}
capture::Status LiveRegion::edit(const LiveCropCommand& command) {
 if (auto status = facts_.check(command); !status.ok()) return status;
 std::visit([this]<class T>(const T& value) {
  if constexpr (std::same_as<T, BeginLiveCrop>) {
   facts_.mode = LiveCaptureMode::Editing;
  } else if constexpr (std::same_as<T, LiveCrop>) {
   const bool full = value.regions.empty();
   auto selected = value.regions;
   if (full) selected.push_back({0, 0, facts_.source_extent.width, facts_.source_extent.height});
   if (!facts_.crop_refusal && (facts_.regions != selected || facts_.full_source != full)) {
    facts_.previous_crop = facts_.committed;
    facts_.previous_regions = std::move(facts_.regions);
    facts_.previous_full_source = facts_.full_source;
   }
   facts_.full_source = full;
   facts_.regions = std::move(selected);
   accept_layout(facts_);
   facts_.mode = LiveCaptureMode::Processing;
  } else if constexpr (std::same_as<T, UndoLiveCrop>) {
   facts_.committed = *facts_.previous_crop;
   facts_.regions = std::move(facts_.previous_regions);
   facts_.full_source = facts_.previous_full_source;
   facts_.previous_full_source = false;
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
 LiveFrameGeometry geometry{facts_.source, facts_.identity, source, sampled, preview};
 geometry.crop_regions.assign_range(facts_.regions);
 return {extent, std::move(geometry)};
}
}  // namespace mmltk::backend::media::live
