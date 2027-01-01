#pragma once
#include "backend/media/capture/status.h"
#include "backend/media/live/ingress/live_capture.h"
#include "backend/media/live/live_capture_geometry.h"
#include "backend/media/capture/screen_capture_session.h"
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

namespace mmltk::backend::media::live {
/// Tracks crop layout revisions in source pixel coordinates independently of transport buffer
/// generations.
class LiveRegion final {
public:
  /// Initialize output capacity, preferred crop and saved placements, starting phone sources
  /// outside edit mode.
  explicit LiveRegion(VisualExtent capacity, LiveSource source = LiveSource::Screen,
                      VisualExtent preferred = kDefaultLiveCrop,
                      std::vector<LiveCropPlacement> placements = {})
      : capacity_(capacity),
        preferred_(preferred),
        placements_(std::move(placements)),
        facts_(LiveCaptureFacts::initial(source, placements_)),
        initial_edit_(source != LiveSource::Phone) {}

  /// Preserve a valid admitted layout and coordinate identity while clearing disconnected phone
  /// geometry.
  void disconnect_phone() {
    if (facts_.source_extent.valid() && !facts_.crop_refusal)
      placements_ = facts_.admitted_placements();
    const auto previous = facts_.identity;
    facts_ = LiveCaptureFacts::initial(LiveSource::Phone, placements_);
    facts_.identity = previous;
  }

  /// Mark the source authorized and awaiting geometry.
  void authorize() noexcept { facts_.mode = LiveCaptureMode::WaitingForSource; }

  /// Detect a valid change in screen session, visible area or transform.
  [[nodiscard]] bool changes(const capture::ScreenGeometry&) const;
  /// Check for a new valid session or a change in source pixel bounds.
  [[nodiscard]] bool changes(capture::CaptureSessionIdentity, VisualExtent) const;
  /// Apply changed screen coordinates and remember their transform, returning false for invalid or
  /// unchanged geometry.
  bool observe(const capture::ScreenGeometry&);
  /// Update source bounds and layout only when a valid session or extent changes.
  bool observe(capture::CaptureSessionIdentity, VisualExtent);
  /// Validate and apply a crop command, preserving the current layout on refusal.
  capture::Status edit(const LiveCropCommand&);

  /// Borrow the latest source, crop and routing facts until the next change.
  const LiveCaptureFacts& facts() const noexcept { return facts_; }

  /// Return a scaled full-source preview during editing or the committed sampled geometry
  /// otherwise.
  LiveOutputGeometry output() const noexcept;

private:
  /// Advance coordinate identity and resolve saved or active placements, returning to editing on
  /// layout refusal.
  void update(std::uint64_t session, VisualExtent bounds);
  /// Limits sampled and preview dimensions in output pixels.
  VisualExtent capacity_{};
  /// Sets desired crop dimensions before centering and clipping to available size.
  VisualExtent preferred_{};
  /// Retains default source-space placements and their model assignments.
  std::vector<LiveCropPlacement> placements_;
  /// Remembers the last accepted screen coordinate mapping.
  std::optional<capture::ScreenGeometry> mapping_;
  /// Publishes admitted geometry, undo state and any rejected layout.
  LiveCaptureFacts facts_{};
  /// Determines whether a new source session enters crop editing before processing.
  bool initial_edit_ = true;
};
}  // namespace mmltk::backend::media::live
