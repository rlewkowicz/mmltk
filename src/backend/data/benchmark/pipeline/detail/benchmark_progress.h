#pragma once
#include "benchmark_trace.h"
#include <array>
#include <utility>
#include <chrono>
#include <atomic>
#include "backend/data/compiler/execution/detail/compile_progress_delivery.h"
#include <exception>
#include <functional>
#include <cstddef>
#include <span>
#include <cstdint>
#include <mutex>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <map>
#include <unordered_map>
#include <vector>
#include "backend/data/benchmark/benchmark_dataset_compiler.h"
#include "backend/data/benchmark/acquisition/detail/benchmark_download.h"

namespace mmltk::backend::data::benchmark_internal {
class ProgressReporter;
class IndexingProgressTotals;

/// Maintains one contribution per admitted artifact under the reporter lock without holding source
/// locks across delivery.
class ArtifactProgressTotals final {
public:
  /// Returns an empty sink when transfers are unobserved, otherwise borrowing this ledger and the
  /// reporter.
  [[nodiscard]] DownloadProgressSink sink(ProgressReporter& reporter);
  /// Replaces one artifact's byte contribution while retaining its largest retry count and any
  /// resume history.
  void update(const DownloadProgress& update, ProgressReporter& reporter);
  /// Replaces extracted image counts per artifact and rejects an aggregate exceeding a nonzero
  /// source total.
  void images(BenchmarkDatasetSource source, const std::string& artifact, std::uint64_t completed,
              std::uint64_t source_total, ProgressReporter& reporter, std::string activity = {});

private:
  /// Records the latest byte counts and accumulated attempt history for one artifact.
  struct Observation {
    /// Counts bytes currently credited to this artifact.
    std::uint64_t completed = 0U;
    /// Holds the reported extent in bytes or zero when unknown.
    std::uint64_t total = 0U;
    /// Retains the greatest observed attempt count beyond the first.
    std::uint64_t retries = 0;
    /// Remembers whether any transfer resumed previously acquired bytes.
    bool resumed = false;
    /// Reflects the latest observation's cache-hit flag.
    bool cached = false;
  };

  /// Aggregates one source's artifact contributions across downloads, retries and extraction.
  struct SourceTotals {
    /// Indexes current transfer observations by artifact identifier.
    std::unordered_map<std::string, Observation> artifacts;
    /// Tracks each artifact's replaceable extracted image count.
    std::unordered_map<std::string, std::uint64_t> images;
    /// Sums credited images across this source's artifacts.
    std::uint64_t completed_images = 0;
    /// Sums current byte contributions including transfers with unknown extents.
    std::uint64_t completed = 0U;
    /// Sums reported nonzero byte extents pending resolution of unknown ones.
    std::uint64_t known_total = 0U;
    /// Counts tracked artifacts whose reported byte total is zero.
    std::uint64_t unknown_count = 0U;
    /// Sums each artifact's largest observed retry count.
    std::uint64_t retries = 0;
    /// Counts artifacts that have resumed at least once.
    std::uint64_t resumed = 0;
    /// Counts current cache hits to distinguish complete source reuse.
    std::uint64_t cached = 0;
  };

  /// Separates transfer and extraction accounting by dataset source.
  std::map<BenchmarkDatasetSource, SourceTotals> sources_;
};

/// Coordinates source progress, row accounting and concurrent pixel updates for asynchronous
/// snapshot delivery.
class ProgressReporter {
public:
  /// Enables delivery for an observer or selected traces and defaults an empty source list to the
  /// custom recipe.
  ProgressReporter(BenchmarkProgressCallback callback, const BenchmarkTraceSink& trace,
                   std::span<const BenchmarkDatasetSource> sources = {},
                   std::function<void(std::exception_ptr)> failed = {});
  /// Destroys delivery before releasing callback captures and progress state.
  ~ProgressReporter();
  /// Joins accepted callbacks before publication or release of borrowed callback state.
  void flush();
  /// Requests best-effort warning delivery and suppresses reporting exceptions.
  void warning(std::string activity) noexcept;

  /// Borrows the compile's row ledger if already initialized.
  [[nodiscard]] IndexingProgressTotals* indexing() noexcept { return indexing_.get(); }

  /// Withdraws completed indexing units and rejects counts exceeding credited progress when
  /// observed.
  void invalidate_indexing(std::uint64_t count);
  /// Returns the existing row ledger or initializes it once from release totals when callbacks are
  /// enabled.
  [[nodiscard]] IndexingProgressTotals* indexing(std::span<const std::uint64_t> totals);
  /// Publishes a phase and its native units without replacing row accounting with concurrent
  /// index-job counts.
  void phase(const DatasetCompilePhase phase, const std::uint64_t completed = 0U,
             const std::uint64_t total = 0U);
  /// Admits a fixed number of component jobs once per observed plan set.
  void label_plans(std::size_t total);
  /// Starts an indexed job or revokes its earlier completion on replay.
  void label_plan_started(std::size_t slot);
  /// Completes an active job once and rejects completion before start.
  void label_plan_completed(std::size_t slot);
  /// Withdraws all admitted component jobs while preserving independent indexing counts.
  void discard_label_plans();
  /// Updates the foreground activity and clears source attribution.
  void activity(std::string activity);
  /// Sets credited images and an optional total, rejecting excess completion and recording
  /// decreases as invalidation.
  void pixels(std::uint64_t completed, std::uint64_t total, bool total_known = true);
  /// Withdraws credited images after flushing producer deltas and rejects overdraw.
  void invalidate_pixels(std::uint64_t count);

  /// Borrows the reporter's shared artifact accounting ledger.
  [[nodiscard]] ArtifactProgressTotals& transfers() noexcept { return transfers_; }

  /// Credits one image to its producer stripe and rejects completion beyond a known total.
  void pixel_completed();
  /// Reports verified tensor slots as finalization progress while keeping pixel work independently
  /// observable.
  void tensor_verified(std::uint64_t completed, std::uint64_t total);
  /// Marks acquisition complete once for the current activity and requests boundary delivery.
  void acquisition_complete();
  /// Updates source activity with optional foreground selection and preserved delivery.
  void source_activity(const BenchmarkDatasetSource source, std::string activity,
                       bool foreground = true, bool preserve = false);
  /// Indicates whether a callback needs artifact and extraction accounting.
  [[nodiscard]] bool transfer_observer_enabled() const noexcept;
  /// Indicates whether a callback needs indexing row observations.
  [[nodiscard]] bool normalization_observer_enabled() const noexcept;
  /// Enables image accounting for callbacks, throughput traces or delivery diagnostics.
  [[nodiscard]] bool pixel_observer_enabled() const noexcept;
  /// Replaces the estimate of occupied output bytes.
  void projected(const std::uint64_t bytes);
  /// Reports cumulative dropped instances and quarantined images separately.
  void rejected(const std::uint64_t dropped, const std::uint64_t quarantined);
  /// Combines one artifact observation with supplied source-wide byte and retry totals.
  void source_transfer(const DownloadProgress& update, const BenchmarkSourceProgress& aggregate);
  /// Sets source image progress and records decreases as withdrawn images.
  void source_images(BenchmarkDatasetSource source, std::uint64_t completed, std::uint64_t total,
                     std::string activity = {});
  /// Clears transient transfer details and records completion with the source's cache status.
  void source_complete(const BenchmarkDatasetSource source, const bool cache_hit);

private:
  friend class ArtifactProgressTotals;
  friend class IndexingProgressTotals;
  /// Applies phase changes under lock, preserving the row ledger and marking terminal tracks
  /// complete.
  void phase_unlocked(std::unique_lock<std::mutex>&, DatasetCompilePhase, std::uint64_t,
                      std::uint64_t, bool indexing_facts = false);
  /// Subtracts credited indexing work under lock and emits an invalidation boundary.
  void invalidate_indexing_unlocked(std::unique_lock<std::mutex>&, std::uint64_t);
  /// Applies transfer status under lock, preserving first activity, byte regression and retry
  /// boundaries.
  void source_transfer_unlocked(std::unique_lock<std::mutex>&, const DownloadProgress&,
                                const BenchmarkSourceProgress&);
  /// Updates image totals under lock and preserves a boundary on progress regression.
  void source_images_unlocked(std::unique_lock<std::mutex>&, BenchmarkDatasetSource, std::uint64_t,
                              std::uint64_t, std::string);
  /// Supplies foreground text when the compile enters a new phase.
  [[nodiscard]] static std::string default_phase_activity(const DatasetCompilePhase phase);
  /// Resets elapsed time on activity changes and defers unattributed traces to delivery.
  void set_activity_unlocked(std::string activity);
  /// Adds to a progress counter or throws overflow with the supplied context.
  static void add_progress(std::uint64_t& target, const std::uint64_t value, const char* context);
  /// Borrows a registered source row or throws for an unknown dataset.
  BenchmarkSourceProgress& source_progress(const BenchmarkDatasetSource source);
  /// Sums source bytes, reports an unknown total if any source lacks one and accounts for
  /// decreases.
  void update_acquisition();
  /// Keeps indexing units on the label track and component jobs in the foreground phase.
  void update_labels();
  /// Replaces bounded source text under lock, clearing stale transfer details when activity
  /// changes.
  void set_source_activity_unlocked(BenchmarkDatasetSource source, std::string activity,
                                    bool foreground = true);
  /// Attributes foreground work to a source only during download or extraction.
  void select_acquisition_source(BenchmarkDatasetSource source);
  /// Emits selected phase and activity diagnostics with optional source attribution.
  void trace_activity(DatasetCompilePhase phase, std::optional<BenchmarkDatasetSource> source,
                      std::string_view activity);
  /// Marks pixel work complete only when the known image total is reached.
  void update_pixel_activity();
  /// Folds all pending producer stripes under lock and rejects overflow or excess images.
  void flush_pixels_unlocked();

  /// Owns the facts required to deliver callbacks and deferred diagnostics after unlocking.
  struct Snapshot {
    /// Copies foreground, source and track progress at materialization time.
    BenchmarkCompileProgress progress;
    /// Holds throughput elapsed time in seconds or zero before measurement begins.
    double pixel_elapsed_seconds = 0;
    /// Requests a deferred trace for an unattributed activity change.
    bool activity_changed = false;
  };

  /// Selects coalescible updates, preserved boundaries, lifecycle events or warning delivery.
  using DeliveryMode = detail::CompileProgressDeliveryMode;
  /// Marks a change for asynchronous delivery while the caller holds the reporter lock.
  void emit(std::unique_lock<std::mutex>&, DeliveryMode mode = DeliveryMode::Dirty);
  /// Captures progress and timing under lock for later callback and trace delivery.
  [[nodiscard]] Snapshot materialize();
  /// Prioritizes indexing, pixels, labels and acquisition while preserving lifecycle phases.
  void select_work_unlocked();
  /// Receives progress snapshots on the delivery path.
  BenchmarkProgressCallback callback_;
  /// Reports asynchronous callback failure to the compile owner.
  std::function<void(std::exception_ptr)> failed_;
  /// Routes selected progress, throughput and delivery observations.
  BenchmarkTraceSink trace_;
  /// Keeps reporting enabled for selected traces even without a callback.
  bool trace_progress_ = false;
  /// Owns the mutable foreground, source and track counters protected by the reporter lock.
  BenchmarkCompileProgress state_;
  /// Anchors whole-second elapsed time for the current activity.
  std::chrono::steady_clock::time_point activity_started_{};
  /// Starts the throughput interval at the first pixel extent update when throughput tracing is
  /// enabled.
  std::chrono::steady_clock::time_point pixel_started_{};
  /// Defers a pending global activity trace until snapshot materialization.
  bool activity_trace_pending_ = false;
  /// Lets producer threads determine whether each image must consume remaining capacity.
  std::atomic<bool> pixel_total_known_{true};
  /// Counts currently credited indexing items or release rows.
  std::uint64_t indexed_completed_ = 0;
  /// Stores the corresponding indexing extent when known.
  std::uint64_t indexed_total_ = 0;
  /// Owns replaceable artifact contributions shared by acquisition producers.
  ArtifactProgressTotals transfers_;
  /// Owns the optional per-release row ledger for this compile.
  std::unique_ptr<IndexingProgressTotals> indexing_;
  /// Tracks the lifecycle of one independently repeatable component job.
  enum class LabelPlan {
    /// Denotes an admitted job awaiting its first start.
    Waiting,
    /// Counts the component as running until its completion is observed.
    Active,
    /// Credits one finished component until discarded or restarted.
    Complete
  };
  /// Stores per-slot state separately from aggregate indexed rows.
  std::vector<LabelPlan> label_plans_;
  /// Counts component slots currently credited as finished.
  std::uint64_t label_completed_ = 0;
  /// Counts component jobs currently preparing labels.
  std::uint64_t label_active_ = 0;
  /// Distinguishes a registered plan set from an uninitialized or discarded one.
  bool labels_admitted_ = false;
  /// Records that the first indexing boundary has been observed.
  bool indexing_started_ = false;
  /// Distinguishes an established extent from an unknown indexing total.
  bool indexing_known_ = false;
  /// Indicates that indexing has settled independently of component readiness.
  bool indexing_settled_ = false;

  /// Isolates one cache-line-aligned producer stripe for image completions.
  struct alignas(64) PixelDelta {
    /// Accumulates image credits until the reporter exchanges them for zero.
    std::atomic<std::uint64_t> completed{0};
  };

  /// Bounds producer accumulation to 64 compile-owned stripes that can all be flushed before
  /// withdrawal.
  std::array<PixelDelta, 64> pixel_deltas_{};
  /// Counts producer updates so unchanged snapshots can skip scanning the stripes.
  std::atomic<std::uint64_t> pixel_events_{0};
  /// Tracks unconsumed image credits when the pixel total is known.
  std::atomic<std::uint64_t> remaining_pixels_{0};
  /// Records the event count sampled at the last stripe flush.
  std::uint64_t observed_pixel_events_ = 0;
  /// Protects ledger mutations and snapshot materialization across concurrent producers.
  std::mutex mutex_;
  /// Owns asynchronous notification and callback delivery when observations are enabled.
  std::unique_ptr<detail::CompileProgressDelivery<Snapshot>> delivery_;
};

/// Counts each release's full-import rows once across retained products and repairs, excluding
/// metadata double counting.
class IndexingProgressTotals final {
public:
  /// Copies declared release totals, counting zero extents as unknown and rejecting aggregate
  /// overflow.
  explicit IndexingProgressTotals(std::span<const std::uint64_t> totals);
  /// Advances an indexed release monotonically and rejects progress beyond an established extent.
  void update(std::size_t release, std::uint64_t completed, ProgressReporter& reporter);
  /// Replaces the credited count and extent with actual imported rows, including an empty release.
  void settle(std::size_t release, std::uint64_t completed, ProgressReporter& reporter);
  /// After joining the replaced importer, withdraws up to the requested rows and reopens even an
  /// empty settled release.
  void invalidate(std::size_t release, ProgressReporter& reporter, std::uint64_t rows = UINT64_MAX);

private:
  /// Tracks one release's contribution across import, settlement and withdrawal.
  struct Observation {
    /// Counts rows credited to the current release.
    std::uint64_t completed = 0;
    /// Stores the current declared or settled row extent.
    std::uint64_t total = 0;
    /// Preserves the initial extent for restoring accounting on withdrawal.
    std::uint64_t declared_total = 0;
    /// Marks the extent confirmed by a completed import.
    bool settled = false;
  };

  /// Publishes row units, extent certainty and settlement under the reporter lock.
  void publish(std::unique_lock<std::mutex>&, ProgressReporter&);
  /// Keeps observations indexed by the release order supplied at construction.
  std::vector<Observation> releases_;
  /// Sums current row contributions from all releases.
  std::uint64_t completed_ = 0;
  /// Sums current release extents even while some remain unknown.
  std::uint64_t total_ = 0;
  /// Counts releases still lacking a declared or settled extent.
  std::size_t unknown_ = 0;
  /// Counts releases awaiting definitive import settlement.
  std::size_t unsettled_ = 0;
};
}  // namespace mmltk::backend::data::benchmark_internal
