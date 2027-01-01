#include "live_class_routing.h"
#include "ingress/live_capture.h"
#include "backend/ml/runtime/analysis_shape.h"
#include <algorithm>
#include <optional>
#include <stdexcept>
#include <utility>

namespace mmltk::backend::media::live {
LiveClassRouting::LiveClassRouting(std::span<const LiveModelSlotState> models,
                                   std::span<const LiveCropRoute> routes) {
  /// Supplies ordered foreground names and joint schemas for joining model catalogs.
  using namespace data::catalog;
  if (models.size() > slots_.size() || routes.size() > ml::runtime::kMaximumAnalysisRegions)
    throw std::invalid_argument("Live routing exceeds capacity");
  // Establish a stable foreground order once. Never interpret unrelated raw output indices as a shared class.
  std::bitset<kLiveModelSlots> active;
  for (const auto& route : routes) {
    if (!route.valid())
      throw std::invalid_argument("Invalid Live crop assignment");
    active.set(route.slot);
  }
  auto provenance = std::make_shared<LiveSampleProvenance>();
  provenance->routes.assign(routes.begin(), routes.end());
  OrderedClassCatalog joined;
  joined.keypoints.emplace();
  std::size_t named{};
  for (std::size_t i = 0; i < models.size(); ++i) {
    const auto& model = models[i];
    if (!active[i] || model.phase != LiveModelPhase::Ready)
      continue;
    auto& slot = slots_[i];
    slot.original = model.catalog;
    provenance->models[i] = model.catalog.artifact;
    if (slot.original.domain != ClassReferenceDomain::Foreground)
      continue;
    if (!slot.original.catalog)
      throw std::invalid_argument("Live foreground model lacks a catalog");
    const auto& source = *slot.original.catalog;
    const auto start = joined.names.size();
    slot.indices.reserve(source.size());
    slot.admitted = true;
    for (std::size_t j = 0; j < source.size(); ++j) {
      const auto& name = source.names()[j];
      const auto& schema = source.keypoints(j);
      const auto it = std::ranges::find(joined.names, name, &ClassName::value);
      const auto index = static_cast<std::size_t>(it - joined.names.begin());
      if (index == kClassCatalogCapacity ||
          (it != joined.names.end() && (*joined.keypoints)[index] != schema)) {
        joined.names.resize(start);
        joined.keypoints->resize(start);
        slot.indices.clear();
        slot.admitted = false;
        break;
      }
      if (it == joined.names.end()) {
        joined.names.push_back({name});
        joined.keypoints->push_back(schema);
      }
      slot.indices.push_back(static_cast<std::int32_t>(index));
    }
    if (slot.admitted && ++named == 1)
      catalog_ = slot.original;
  }
  if (named > 1)
    catalog_ = {std::make_shared<const ClassCatalog>(joined), ClassReferenceDomain::Foreground,
                static_cast<std::uint32_t>(joined.names.size())};
  if (!named) {
    for (std::size_t i = 0; i < models.size(); ++i) {
      auto& slot = slots_[i];
      if (active[i] && models[i].phase == LiveModelPhase::Ready &&
          slot.original.domain == ClassReferenceDomain::RawOutputSlot) {
        catalog_ = slot.original;
        slot.admitted = true;
        break;
      }
    }
  }
  routes_.reserve(routes.size());
  for (const auto& route : routes) {
    const auto& slot = slots_[route.slot];
    auto& compiled = routes_.emplace_back();
    compiled.valid = slot.admitted;
    if (compiled.valid && !route.classes.empty()) {
      compiled.excluded.set();
      for (const auto& name : route.classes) {
        const auto index =
            slot.original.catalog ? slot.original.catalog->resolve(name) : std::nullopt;
        if (!index || *index >= slot.indices.size()) {
          compiled.valid = false;
          break;
        }
        compiled.excluded.reset(slot.indices[*index]);
      }
    }
    complete_ &= compiled.valid;
  }
  provenance_ = std::move(provenance);
}
}  // namespace mmltk::backend::media::live
