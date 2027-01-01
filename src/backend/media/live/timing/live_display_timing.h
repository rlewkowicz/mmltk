#pragma once
#include "backend/media/live/ingress/live_capture.h"
#include "live_performance_window.h"
#include "backend/media/capture/capture_types.h"
#include <array>
#include <cstdint>

namespace mmltk::backend::media::live::performance {
/// Correlate scalar commit and presentation facts without retaining images or extending receiver
/// leases.
class DisplayTiming final {
public:
  /// Describe one product submitted for presentation with its originating source and pacing.
  struct Product {
    /// Identify the exact source arrival whose pixels were committed.
    capture::SourceArrival arrival{};
    /// Join presentation feedback to this product's publication number.
    std::uint64_t revision{};
    /// Record monotonic product time in nanoseconds no earlier than source arrival.
    std::uint64_t product_ns{};
    /// Identify the contributing model generation, using zero for unmodeled output.
    std::uint64_t model_generation{};
    /// Supply optional source production time in nanoseconds for producer-to-display age.
    std::uint64_t produced_ns{};
    /// Carry the originating peer epoch for matching physical feedback.
    std::uint64_t peer{};
    /// Preserve the intentional delay associated with this displayed product.
    LivePacing pacing{};
  };

  /// Describe the detector endpoint used to measure postprocessing delay.
  struct DetectorEnd {
    /// Locate detector completion in nanoseconds between arrival and product time.
    std::uint64_t ns;
    /// Mark the detector timestamp as inferred for postprocessing timing.
    bool estimated;
  };

  /// Reset processing aggregates and advance the measurement generation while retaining capture
  /// identities.
  void reset_processing() noexcept;
  /// Clear peer-specific presentation state at a monotonic nanosecond barrier and report visible
  /// state change.
  bool retire_peer(std::uint64_t now) noexcept;
  /// Remember a valid product and sample first-arrival and eligible detector delays without
  /// double-counting redraws.
  void committed(Product product, DetectorEnd detector = {}, bool following = true) noexcept;
  /// Match feedback to committed products, reject invalid clock order and report changes, newly
  /// sampled facts or loss.
  bool presented(const LiveTiming&, const LivePresentationFeedback&, std::uint64_t now) noexcept;
  /// Update the requested performance interval, suppressing incomplete screen samples and deriving
  /// current display lag.
  void merge(LivePerformance&) const noexcept;

private:
  /// Keep one committed product with generation-specific timing and presentation proof state.
  struct Commit {
    /// Retain scalar source and publication facts for delayed compositor feedback.
    Product product{};
    /// Distinguish products committed before a processing reset.
    std::uint64_t generation{};
    /// Preserve detector completion nanoseconds for the analyzed presentation record.
    std::uint64_t detector_end{};
    /// Allow one presentation proof for an eligible analyzed source in this generation.
    bool pending_model_proof{};
  };

  /// Remember the first qualifying screen observation of a source per processing generation.
  struct Screen {
    /// Identify the processing interval lineage that owns this observation.
    std::uint64_t generation{};
    /// Measure milliseconds from product creation to visible presentation.
    double screen_ms{};
    /// Measure milliseconds from source arrival to visible presentation.
    double age_ms{};
    /// Mark a visible endpoint inferred without confirmed presentation timing.
    bool estimated{};
  };

  /// Deduplicate postprocessing and presentation samples for one physical arrival.
  struct Source {
    /// Check the full arrival identity when ordinal-indexed storage is reused.
    capture::SourceArrival arrival{};
    /// Prevent repeated postprocessing samples for one source in the current generation.
    std::uint64_t post_generation{};
    /// Keep the first display timing across subsequent presentations of the same source.
    Screen screen{};
  };

  /// Associate a displayed texture with its first screen observation and pacing.
  struct Display {
    /// Compare the visible source ordinal with the newest arrival to compute frame lag.
    std::uint64_t ordinal{};
    /// Order equal-time feedback and untimed losses by the presented texture.
    std::uint64_t texture{};
    /// Preserve the displayed source's first measured timing for current-generation reporting.
    Screen observation{};
    /// Report the intentional delay of the product that actually reached the display.
    LivePacing pacing{};
  };

  /// Track the currently visible source independently of aggregate timing samples.
  Display current_;

  /// Remember a model generation with presentation proof in a recent native timing period.
  struct AnalyzedWindow {
    /// Select the measured period by its monotonic clock index.
    std::uint64_t epoch{};
    /// Identify the analyzed generation observed on screen in that period.
    std::uint64_t model{};
  };

  /// Mark the notice interval incomplete and invalidate the preceding interval when missing
  /// observations overlap it.
  void mark_loss(std::uint64_t first, std::uint64_t last, std::uint64_t now) noexcept;
  /// Retain the latest occupant of each of 128 revision-indexed commit positions.
  std::array<Commit, 128> products_{};
  /// Hold 128 ordinal-indexed source observations and expire older occupants on collision.
  std::array<Source, 128> sources_{};
  /// Keep presentation proof for the current and preceding native periods.
  std::array<AnalyzedWindow, 2> analyzed_windows_{};
  /// Store affected period indices plus one to distinguish empty loss markers.
  std::array<std::uint64_t, 2> lost_{};
  /// Accumulate detector-end to product delays for followed sources.
  TimedMeasurement post_;
  /// Measure arrival to first product once per accepted source identity.
  TimedMeasurement source_to_product_;
  /// Accumulate first visible presentation delays relative to product creation.
  TimedMeasurement screen_;
  /// Accumulate first visible presentation ages relative to source arrival.
  TimedMeasurement source_to_display_;
  /// Reject older untimed failures after a more recent texture failure.
  std::uint64_t last_failure_texture_{};
  /// Prevent older textures from restoring visibility after an uncertain untimed loss.
  std::uint64_t uncertain_after_texture_{};
  /// Separate processing statistics across resets without losing source deduplication.
  std::uint64_t generation_{1};
  /// Prevent older or simultaneous timed feedback from restoring a visible image across peer
  /// retirement, using monotonic nanoseconds.
  std::uint64_t barrier_ns_{};
  /// Order current-surface display feedback by monotonic presentation time in nanoseconds.
  std::uint64_t last_display_ns_{};
  /// Track the newest surface identity for visible-state updates.
  std::uint32_t current_surface_{};
  /// Exclude further visible-state updates from a surface already reported hidden.
  std::uint32_t hidden_surface_{};
  /// Retain the latest presentation outcome while discards preserve the preceding visible image.
  LivePresentationStatus status_ = LivePresentationStatus::Waiting;
};
}  // namespace mmltk::backend::media::live::performance
