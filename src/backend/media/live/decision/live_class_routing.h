#pragma once
#include "backend/media/live/live_capture_geometry.h"
#include "backend/media/live/live_sample_provenance.h"
#include "backend/data/catalog/class_catalog.h"
#include "backend/ml/runtime/analysis_catalog.h"
#include <array>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace mmltk::backend::media::live {
struct LiveModelSlotState;

/// Freezes a catalog join and class filters for one assignment of crops to models.
class LiveClassRouting final {
public:
  /// Join compatible foreground catalogs in slot order or admit the first ready routed raw model
  /// when no foreground catalog qualifies.
  LiveClassRouting(std::span<const LiveModelSlotState>, std::span<const LiveCropRoute>);

  /// Check whether every configured crop has a compatible model and class selection.
  [[nodiscard]] bool complete() const noexcept { return complete_; }

  /// Borrow the shared class meaning for routed results.
  [[nodiscard]] const ml::runtime::AnalysisCatalog& catalog() const noexcept { return catalog_; }

  /// Borrow immutable model artifact and crop assignment evidence for retained samples.
  [[nodiscard]] const std::shared_ptr<const LiveSampleProvenance>& provenance() const noexcept {
    return provenance_;
  }

  /// Count configured crops including unavailable routes.
  [[nodiscard]] std::size_t size() const noexcept { return routes_.size(); }

  /// Return false for an unavailable crop, incompatible catalog or unknown requested class.
  [[nodiscard]] bool Valid(std::size_t region) const noexcept {
    return region < routes_.size() && routes_[region].valid;
  }

  /// Borrow the requested model and classes for a crop or throw for an invalid position.
  [[nodiscard]] const LiveCropRoute& assignment(std::size_t region) const {
    return provenance_->routes.at(region);
  }

  /// Borrow excluded shared class bits for a checked crop index.
  [[nodiscard]] const auto& excluded(std::size_t region) const {
    return routes_.at(region).excluded;
  }

  /// Borrow the original class meaning for a checked model slot.
  [[nodiscard]] const ml::runtime::AnalysisCatalog& model(std::size_t slot) const {
    return slots_.at(slot).original;
  }

  /// Borrow the foreground-to-shared index mapping for a checked slot, empty for raw labels.
  [[nodiscard]] std::span<const std::int32_t> indices(std::size_t slot) const {
    return slots_.at(slot).indices;
  }

private:
  /// Retains one model's original semantics and complete remapping decision.
  struct Slot {
    /// Preserves the active ready model's admitted catalog and artifact.
    ml::runtime::AnalysisCatalog original;
    /// Translates original foreground indices into the joined class order.
    std::vector<std::int32_t> indices;
    /// Marks a compatible foreground catalog or the sole selected raw output domain.
    bool admitted{};
  };

  /// Holds the resolved filter and availability of a single crop.
  struct Route {
    /// Suppresses every shared class outside the requested named subset.
    std::bitset<data::catalog::kClassCatalogCapacity> excluded;
    /// Requires an admitted model and successful resolution of all requested names.
    bool valid{};
  };

  /// Indexes catalog mappings by fixed model position.
  std::array<Slot, kLiveModelSlots> slots_{};
  /// Maintains filters in the same order as submitted crop descriptors.
  std::vector<Route> routes_;
  /// Shares artifact identities and original route requests beyond the active configuration.
  std::shared_ptr<const LiveSampleProvenance> provenance_;
  /// Keeps the stable joined foreground order or one unmerged raw domain.
  ml::runtime::AnalysisCatalog catalog_{};
  /// Remains true only while all route resolutions succeed.
  bool complete_ = true;
};
}  // namespace mmltk::backend::media::live
