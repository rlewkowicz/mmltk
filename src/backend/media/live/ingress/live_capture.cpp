#include "detail/live_region.h"
#include "live_capture.h"
#include "live_capture_geometry.h"
#include "common/types/generation.h"
#include <algorithm>
#include <concepts>
#include <optional>
#include <stdexcept>
#include <cstdint>
#include <span>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace mmltk::backend::media::live {
VisualRegion live_crop_bounds(std::span<const VisualRegion> regions) {
  if (regions.empty())
    throw std::invalid_argument("Live needs at least one crop");
  auto bounds = regions.front();
  for (const auto& region : regions.subspan(1)) {
    const auto right =
        std::max(std::uint64_t{bounds.x} + bounds.width, std::uint64_t{region.x} + region.width);
    const auto bottom =
        std::max(std::uint64_t{bounds.y} + bounds.height, std::uint64_t{region.y} + region.height);
    bounds.x = std::min(bounds.x, region.x);
    bounds.y = std::min(bounds.y, region.y);
    if (right - bounds.x > UINT32_MAX || bottom - bounds.y > UINT32_MAX)
      throw std::invalid_argument("Live crop bounds overflow");
    bounds.width = static_cast<std::uint32_t>(right - bounds.x);
    bounds.height = static_cast<std::uint32_t>(bottom - bounds.y);
  }
  return bounds;
}

std::vector<LiveCropPlacement> LiveCaptureFacts::admitted_placements() const {
  if (crop_refusal)
    throw std::invalid_argument(*crop_refusal);
  if (regions.empty())
    throw std::invalid_argument("Live has no admitted crop layout");
  if (!routes.empty() && regions.size() != routes.size())
    throw std::invalid_argument("Live crop routes do not match the admitted layout");
  if (full_source)
    return {};
  std::vector<LiveCropPlacement> result;
  result.reserve(regions.size());
  for (const auto& region : regions) {
    if (!region.fits_within(source_extent))
      throw std::invalid_argument("Live crop placement exceeds source");
    result.push_back({static_cast<std::int32_t>(std::int64_t{region.x} -
                                                (source_extent.width - region.width) / 2),
                      static_cast<std::int32_t>(std::int64_t{region.y} -
                                                (source_extent.height - region.height) / 2),
                      {region.width, region.height},
                      routes.empty() ? LiveCropRoute{} : routes[result.size()]});
  }
  return result;
}

void LiveCaptureFacts::desktop_route(bool direct, bool qualifying,
                                     std::optional<capture::ScreenStorage> storage,
                                     std::string refusal) {
  desktop_transport =
      direct ? capture::DesktopTransport::DesktopVramDma : capture::DesktopTransport::PipeWire;
  desktop_storage = storage;
  qualification_run = direct && qualifying;
  route_verified = direct && storage == capture::ScreenStorage::DmaBuf && !qualifying;
  transport_refusal = direct ? std::string{} : refusal.substr(0, 512);
}

namespace {
/// Protect slots referenced by active, previous, rejected or saved layouts even when defaults
/// cannot currently resolve.
void protect_layout_slots(LiveCaptureFacts& facts,
                          std::span<const LiveCropPlacement> retained) noexcept {
  auto& slots = facts.protected_slots;
  slots.fill(false);
  const auto protect = [&](const LiveCropRoute& route) {
    if (route.slot < slots.size())
      slots[route.slot] = true;
  };
  if ((!facts.regions.empty() && facts.routes.empty()) ||
      (!facts.previous_regions.empty() && facts.previous_routes.empty()))
    slots[0] = true;
  for (const auto& crop : retained)
    protect(crop.route);
  for (const auto& crop : facts.rejected_placements)
    protect(crop.route);
  for (const auto& route : facts.routes)
    protect(route);
  for (const auto& route : facts.previous_routes)
    protect(route);
}
}  // namespace

LiveCaptureFacts LiveCaptureFacts::initial(LiveSource source,
                                           std::span<const LiveCropPlacement> placements) {
  constexpr auto mode = [](LiveSource value) constexpr {
    switch (value) {
      case LiveSource::Screen:
        return LiveCaptureMode::Selecting;
      case LiveSource::Phone:
      case LiveSource::VideoDevice:
        return LiveCaptureMode::WaitingForSource;
    }
    throw "Declare the initial capture mode of this Live source";
  };
  static_assert([mode] {
    for (const auto entry : frameworks::reflection::enum_entries<LiveSource>())
      static_cast<void>(mode(entry.value));
    return true;
  }());
  for (const auto entry : frameworks::reflection::enum_entries<LiveSource>()) {
    if (source != entry.value)
      continue;
    LiveCaptureFacts facts{.source = source, .mode = mode(entry.value)};
    protect_layout_slots(facts, placements);
    return facts;
  }
  throw std::invalid_argument("Invalid Live source");
}

namespace {
/// Check source bounds, route count, same-model overlap and receiver capacity, returning the
/// enclosing rectangle on success.
capture::Status check_layout(std::span<const VisualRegion> regions,
                             std::span<const LiveCropRoute> routes, const LiveCaptureFacts& facts,
                             VisualRegion& bounds) {
  /// Marks layouts outside source, model or receiver limits as invalid arguments.
  using capture::StatusCode;
  if (regions.size() > facts.maximum_regions)
    return {StatusCode::kInvalidArgument, "Too many Live crops"};
  if (!valid_crop_routes(routes, regions.size()))
    return {StatusCode::kInvalidArgument, "Invalid Live crop model or classes"};
  auto slot = [&](auto it) {
    return routes.empty() ? 0U : routes[it - regions.begin()].slot;
  };
  for (auto i = regions.begin(); i != regions.end(); ++i) {
    if (!i->fits_within(facts.source_extent))
      return {StatusCode::kInvalidArgument, "Live crops must be positive and fit the source"};
    for (auto j = regions.begin(); j != i; ++j)
      if (slot(i) == slot(j) && i->x < j->x + j->width && j->x < i->x + i->width &&
          i->y < j->y + j->height && j->y < i->y + i->height)
        return {StatusCode::kInvalidArgument, "Crops assigned to the same model cannot overlap"};
  }
  bounds = regions.empty()
               ? VisualRegion{0, 0, facts.source_extent.width, facts.source_extent.height}
               : live_crop_bounds(regions);
  if (!VisualExtent{bounds.width, bounds.height}.fits_within(facts.maximum_crop))
    return {StatusCode::kInvalidArgument,
            "Live image exceeds receiver capacity. Select a smaller crop."};
  return {};
}

/// Represent an all-default assignment as an empty route list.
void normalize_routes(std::vector<LiveCropRoute>& routes) {
  if (std::ranges::all_of(
          routes, [](const auto& route) { return route.slot == 0 && route.classes.empty(); }))
    routes.clear();
}

/// Resolve saved offsets relative to source center and reject layouts outside the source or
/// receiver.
capture::Status resolve_layout(std::span<const LiveCropPlacement> placements,
                               const LiveCaptureFacts& facts, std::vector<VisualRegion>& regions,
                               std::vector<LiveCropRoute>& routes, VisualRegion& bounds) {
  const auto [width, height] = facts.source_extent;
  regions.clear();
  routes.clear();
  for (const auto& [dx, dy, size, route] : placements) {
    routes.push_back(route);
    const auto x = (std::int64_t{width} - size.width) / 2 + dx;
    const auto y = (std::int64_t{height} - size.height) / 2 + dy;
    if (!size.valid() || x < 0 || y < 0 || x + size.width > width || y + size.height > height)
      return {capture::StatusCode::kInvalidArgument,
              "Saved Live crop falls outside the source. Correct its size or offset."};
    regions.push_back(
        {static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y), size.width, size.height});
  }
  return check_layout(regions, routes, facts, bounds);
}

/// Commit validated crops, clearing refusals and optionally preserving one changed layout for undo.
void accept_layout(LiveCaptureFacts& facts, std::vector<VisualRegion> regions,
                   std::vector<LiveCropRoute> routes, VisualRegion bounds, bool remember) {
  const bool full = regions.empty();
  if (full)
    regions.push_back(bounds);
  normalize_routes(routes);
  if (remember && !facts.crop_refusal &&
      (facts.regions != regions || facts.routes != routes || facts.full_source != full)) {
    facts.previous_crop = facts.committed;
    facts.previous_regions = std::move(facts.regions);
    facts.previous_routes = std::move(facts.routes);
    facts.previous_full_source = facts.full_source;
  }
  facts.full_source = full;
  facts.regions = std::move(regions);
  facts.routes = std::move(routes);
  facts.committed = bounds;
  facts.crop_refusal.reset();
  facts.rejected_placements.clear();
}

/// Validate command phase, geometry identity and undo availability before changing a layout.
capture::Status check_command(const LiveCaptureFacts& facts, const LiveCropCommand& command,
                              VisualRegion& bounds) {
  return std::visit(
      [&]<class T>(const T& value) -> capture::Status {
        if constexpr (std::same_as<T, LiveCrop>) {
          if (facts.mode != LiveCaptureMode::Editing || facts.identity != value.identity)
            return {capture::StatusCode::kInvalidArgument, "Live crop is stale"};
          return check_layout(value.regions, value.routes, facts, bounds);
        } else if constexpr (std::same_as<T, BeginLiveCrop>) {
          if (facts.mode != LiveCaptureMode::Processing)
            return {capture::StatusCode::kNotReady,
                    "Live crop editor cannot open in the current capture state"};
        } else if constexpr (std::same_as<T, UndoLiveCrop>) {
          if (facts.mode != LiveCaptureMode::Processing || facts.identity != value.identity ||
              facts.crop_refusal || !facts.previous_crop)
            return {capture::StatusCode::kNotReady,
                    "No previous crop is available for this source"};
        } else {
          static_assert(std::same_as<T, CancelLiveCrop>);
          if (facts.crop_refusal)
            return {capture::StatusCode::kInvalidArgument, *facts.crop_refusal};
        }
        return {};
      },
      command);
}
}  // namespace

capture::Status LiveCaptureFacts::check(const LiveCropCommand& command) const {
  VisualRegion bounds;
  return check_command(*this, command, bounds);
}

bool LiveRegion::changes(const capture::ScreenGeometry& source) const {
  return source.identity.valid() && source.width() && source.height() &&
         (!mapping_ || mapping_->identity.session != source.identity.session ||
          mapping_->visible != source.visible || mapping_->transform != source.transform);
}

bool LiveRegion::changes(capture::CaptureSessionIdentity identity, VisualExtent bounds) const {
  return identity.valid() && bounds.valid() &&
         (facts_.identity.session != identity.session || facts_.source_extent != bounds);
}

bool LiveRegion::observe(const capture::ScreenGeometry& source) {
  if (!changes(source))
    return false;
  update(source.identity.session, {source.width(), source.height()});
  mapping_ = source;
  return true;
}

bool LiveRegion::observe(capture::CaptureSessionIdentity identity, VisualExtent bounds) {
  if (!changes(identity, bounds))
    return false;
  update(identity.session, bounds);
  return true;
}

void LiveRegion::update(std::uint64_t session, VisualExtent bounds) {
  const VisualExtent maximum{std::min(bounds.width, capacity_.width),
                             std::min(bounds.height, capacity_.height)};
  const auto width = std::min(preferred_.width, maximum.width);
  const auto height = std::min(preferred_.height, maximum.height);
  const VisualRegion centered{(bounds.width - width) / 2, (bounds.height - height) / 2, width,
                              height};
  const bool replacement = facts_.identity.session != session;
  const bool reconnected = !replacement && facts_.mode == LiveCaptureMode::WaitingForSource;
  const bool use_saved = replacement || reconnected;
  std::vector<LiveCropPlacement> requested;
  if (!use_saved)
    requested = facts_.crop_refusal ? facts_.rejected_placements : facts_.admitted_placements();
  if (replacement) {
    facts_.identity = {session, 1};
    facts_.mode = initial_edit_ ? LiveCaptureMode::Editing : LiveCaptureMode::Processing;
  } else {
    facts_.identity.generation =
        common::types::advance_monotonic_identity(facts_.identity.generation);
    if (reconnected)
      facts_.mode = LiveCaptureMode::Processing;
  }
  facts_.source_extent = bounds;
  facts_.maximum_crop = maximum;
  facts_.default_crop = centered;
  VisualRegion selected;
  auto status =
      resolve_layout(placements_, facts_, facts_.default_regions, facts_.default_routes, selected);
  if (!status) {
    facts_.default_regions.clear();
    facts_.default_routes.clear();
  } else
    normalize_routes(facts_.default_routes);
  facts_.previous_crop.reset();
  facts_.previous_regions.clear();
  facts_.previous_routes.clear();
  facts_.previous_full_source = false;
  if (use_saved || requested == placements_) {
    facts_.regions = facts_.default_regions;
    facts_.routes = facts_.default_routes;
  } else {
    status = resolve_layout(requested, facts_, facts_.regions, facts_.routes, selected);
  }
  if (!status) {
    if (use_saved)
      requested = placements_;
    facts_.full_source = requested.empty();
    facts_.crop_refusal = std::move(status.message);
    facts_.rejected_placements = std::move(requested);
    facts_.regions.clear();
    facts_.routes.clear();
    facts_.committed = {};
    facts_.mode = LiveCaptureMode::Editing;
  } else {
    accept_layout(facts_, std::move(facts_.regions), std::move(facts_.routes), selected, false);
  }
  protect_layout_slots(facts_, placements_);
}

capture::Status LiveRegion::edit(const LiveCropCommand& command) {
  VisualRegion bounds;
  if (auto status = check_command(facts_, command, bounds); !status.ok())
    return status;
  std::visit(
      [this, bounds]<class T>(const T& value) {
        if constexpr (std::same_as<T, BeginLiveCrop>) {
          facts_.mode = LiveCaptureMode::Editing;
        } else if constexpr (std::same_as<T, LiveCrop>) {
          accept_layout(facts_, value.regions, value.routes, bounds, true);
          protect_layout_slots(facts_, placements_);
          facts_.mode = LiveCaptureMode::Processing;
        } else if constexpr (std::same_as<T, UndoLiveCrop>) {
          facts_.committed = *facts_.previous_crop;
          facts_.regions = std::move(facts_.previous_regions);
          facts_.routes = std::move(facts_.previous_routes);
          facts_.full_source = facts_.previous_full_source;
          facts_.previous_full_source = false;
          facts_.previous_crop.reset();
          protect_layout_slots(facts_, placements_);
        } else {
          static_assert(std::same_as<T, CancelLiveCrop>);
          if (facts_.identity.session)
            facts_.mode = LiveCaptureMode::Processing;
          else
            initial_edit_ = false;
        }
      },
      command);
  return {};
}

LiveOutputGeometry LiveRegion::output() const noexcept {
  const auto source = facts_.source_extent;
  const bool preview = facts_.mode == LiveCaptureMode::Editing;
  const auto sampled = preview ? VisualRegion{0, 0, source.width, source.height} : facts_.committed;
  VisualExtent extent{sampled.width, sampled.height};
  if (preview)
    extent = extent.scaled_to_fit(capacity_);
  LiveFrameGeometry geometry{facts_.source, facts_.identity, source, sampled, preview};
  geometry.crop_regions.assign_range(facts_.regions);
  return {extent, std::move(geometry)};
}
}  // namespace mmltk::backend::media::live
