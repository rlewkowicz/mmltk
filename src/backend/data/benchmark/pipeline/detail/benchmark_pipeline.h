#pragma once
#include "benchmark_trace.h"
#include "storage/storage_reservation.h"
#include "images/benchmark_image_facts.h"
#include "acquisition/detail/benchmark_cache.h"
#include "compile_execution.h"
#include "storage/file_work_queue.h"
#include "compiled/compiled_format.h"
#include "common/types/cancellation_observation.h"
#include <cstddef>
#include <chrono>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <utility>
#include <string_view>
#include "backend/imaging/resample/image_resize.h"

namespace mmltk::backend::data::benchmark_internal {
class BenchmarkCurl;
class BenchmarkSplitWriter;
struct PreparedBenchmarkSplit;
struct BenchmarkLabelChunk;
class BenchmarkLabelInput;
class BenchmarkLabelWorkspace;

/// Bounds outstanding physical work and settles entries in readiness order outside CPU lanes,
/// leaving metadata order to the caller. Keep execution and callback captures alive through
/// destruction. Each entry leaves the window before its single callback handles the physical
/// result. A failed subscription or wait hook drains accepted borrowers before propagating the
/// first error. A throwing hook is never retried. Destruction drains without throwing.
class BenchmarkCompletionWindow final {
public:
  /// Reserves at least one entry and borrows optional execution and callback captures through
  /// draining.
  explicit BenchmarkCompletionWindow(std::size_t capacity, detail::CompileExecution* = nullptr,
                                     std::function<void()> waiting = {});
  /// Drains accepted entries and suppresses the final reported exception.
  ~BenchmarkCompletionWindow();
  /// Prevents duplicate settlement of the same physical borrowers.
  BenchmarkCompletionWindow(const BenchmarkCompletionWindow&) = delete;
  /// Keeps accepted work attached to its original notification state.
  BenchmarkCompletionWindow& operator=(const BenchmarkCompletionWindow&) = delete;
  /// Reaps ready entries and waits if necessary to free one slot.
  void make_room();
  /// Accepts a completion and its one-shot error policy, rejecting a full window and draining after
  /// subscription failure.
  void push(detail::CompileExecution::Completion, std::function<void(std::exception_ptr)>);
  /// Processes ready entries without waiting unless a recorded failure requires draining.
  void reap();
  /// Settles one entry when nonempty, draining accepted work before reporting control or callback
  /// errors.
  void wait_one();
  /// Joins all accepted borrowers and rethrows the first control or callback failure without
  /// retrying a failed wait hook.
  void drain();
  /// Counts entries still held, including ready entries awaiting collection.
  [[nodiscard]] std::size_t size() const noexcept;

private:
  struct Impl;
  /// Owns the bounded entries and their shared notification registration.
  std::unique_ptr<Impl> impl_;
};

/// Coordinates physical image identity, label projection and staged output under one compile
/// resource budget.
class BenchmarkCompilePipeline final {
  friend class BenchmarkSourcePublication;

public:
  /// Configures shared CPU admission and readiness, deriving a workspace plan when none is
  /// supplied.
  explicit BenchmarkCompilePipeline(std::size_t workers, std::span<const int> cpus = {},
                                    detail::CompileExecutionLimits = {},
                                    mmltk::common::concurrency::CancellationObservation = {},
                                    BenchmarkTraceSink = {});
  /// Releases transport, retires outstanding borrowers and reports selected pipeline measurements.
  ~BenchmarkCompilePipeline();
  /// Prevents duplicating ownership of registered writers and execution.
  BenchmarkCompilePipeline(const BenchmarkCompilePipeline&) = delete;
  /// Keeps callbacks attached to the execution that admitted them.
  BenchmarkCompilePipeline& operator=(const BenchmarkCompilePipeline&) = delete;
  /// Borrows the common scheduler for resource reservations and task submission.
  [[nodiscard]] detail::CompileExecution& execution() noexcept;
  /// Borrows the shared transfer service, constructing it on first use.
  [[nodiscard]] BenchmarkCurl& curl();
  /// Borrows the bounded file queue for cache and label output work.
  [[nodiscard]] detail::FileWorkQueue& files() noexcept;
  /// Borrows the compile-wide storage reservation pool.
  [[nodiscard]] detail::StorageReservationPool& storage() noexcept;
  /// Submits missing physical slots and joins every requested member before propagating the first
  /// admission or completion failure.
  void write_remaining(BenchmarkSplitWriter&, const PreparedBenchmarkSplit&,
                       std::span<const std::size_t>);
  /// Returns a handle for submitted image work or an empty completion if unavailable.
  [[nodiscard]] detail::CompileExecution::Completion image_completion(const std::filesystem::path&,
                                                                      std::uint64_t) const;
  /// Returns the current dependency's completion or an empty handle when absent.
  [[nodiscard]] detail::CompileExecution::Completion label_completion(const std::filesystem::path&,
                                                                      std::uint64_t,
                                                                      std::string_view) const;
  /// Subscribes outside the lock only for a matching publication and exact annotation generation,
  /// otherwise returning false.
  [[nodiscard]] bool subscribe_labels(const BenchmarkSourcePublication&, std::uint64_t,
                                      std::string_view, std::uint64_t original_generation,
                                      std::function<void(std::exception_ptr)>) const;
  /// Marks membership resolved so label waits can stop for unbound images without geometry.
  void membership_ready();
  /// Assigns a physical identity to a borrowed writer slot and rejects conflicting assignments.
  void bind_slot(const std::filesystem::path&, std::uint64_t, BenchmarkSplitWriter&, std::uint32_t);
  /// Binds one writer before acquisition so the first image or label publication allocates its
  /// stable slot.
  void bind_source(const std::filesystem::path&, BenchmarkSplitWriter&, AnnotationSource);
  /// Returns the physical writer index when the image has a binding.
  [[nodiscard]] std::optional<std::uint32_t> image_slot(const std::filesystem::path&,
                                                        std::uint64_t) const;
  /// Waits outside CPU lanes for submitted image work and propagates its failure or session
  /// interruption.
  void wait_image(const std::filesystem::path&, std::uint64_t);
  /// Captures a lease and source revision during mutation, optionally overriding one repaired image
  /// and deferring the single-worker join.
  [[nodiscard]] BenchmarkSourcePublication source_publication(
      const std::filesystem::path&, std::shared_ptr<const ArtifactLease>,
      std::optional<std::uint64_t> repaired_image = {}, bool defer_pixels = false);
  /// Returns the default physical revision for the root, creating its identity if needed.
  [[nodiscard]] BenchmarkSourceGeneration source_generation(const std::filesystem::path&);
  /// Returns the revision for a particular image including any individual repair.
  [[nodiscard]] BenchmarkSourceGeneration image_generation(const std::filesystem::path&,
                                                           std::uint64_t);
  /// Joins and invalidates one image and its labels under a new physical revision.
  void retire_image(const std::filesystem::path&, std::uint64_t);
  /// Publishes nonzero pixel dimensions for a current revision, ignoring stale facts and rejecting
  /// contradictions.
  void geometry_ready(const BenchmarkImageGeometry&);
  /// Shares retained header information when available without promising encoded body bytes.
  [[nodiscard]] std::shared_ptr<const BenchmarkEncodedImage> image_input(
      const std::filesystem::path&, std::uint64_t) const;
  /// Copies current dimensions and revision once geometry is known.
  [[nodiscard]] std::optional<BenchmarkImageGeometry> geometry(const std::filesystem::path&,
                                                               std::uint64_t) const;
  /// Accepts or reuses a matching claim without waiting for projection, returning false on stale or
  /// disabled admission and rejecting mismatched image IDs. Image state joins the retained
  /// normalized result with physical facts.
  bool labels_ready(const BenchmarkSourcePublication&, std::uint64_t, BenchmarkLabelInput,
                    std::string_view dependency, std::uint64_t original_generation = 0,
                    unsigned priority = 0);
  /// Shares the current dependency's projected product if published, including metadata-only
  /// incremental results.
  [[nodiscard]] std::shared_ptr<const BenchmarkLabelChunk> image_labels(
      const std::filesystem::path&, std::uint64_t, std::string_view dependency) const;
  /// Recognizes pending or settled claims for the current generation unless another selection
  /// displaced their incremental output.
  [[nodiscard]] bool has_image_labels(const std::filesystem::path&, std::uint64_t,
                                      std::string_view dependency,
                                      std::uint64_t original_generation = 0) const;
  /// Waits for projection outside CPU lanes, returning null on withdrawal or unavailable membership
  /// and propagating failed geometry reads.
  [[nodiscard]] std::shared_ptr<const BenchmarkLabelChunk> wait_image_labels(
      const std::filesystem::path&, std::uint64_t, std::string_view dependency,
      std::uint64_t original_generation = 0);
  /// Joins one withdrawn dependency and invalidates output only if that claim still owns the slot.
  void retire_labels(const std::filesystem::path&, std::uint64_t, std::string_view dependency);
  /// Updates original annotation revision and drains withdrawn labels while retaining physical
  /// facts and pixel work.
  void original_generation(const std::filesystem::path&, std::uint64_t, bool withdrawn);
  /// Sets the square target in pixels, resize policy and optional observers for admitted projection
  /// and selected writes. Admission observations run before projection, outside locks.
  void label_configuration(std::uint32_t, mmltk::backend::imaging::resample::ImageResizeMode,
                           std::function<void(const std::filesystem::path&, std::uint64_t,
                                              const BenchmarkLabelWorkspace&)> = {},
                           std::function<void(const std::filesystem::path&, std::uint64_t)> = {});
  /// Withdraws admission for one root, joins its borrowers and clears its products while retaining
  /// other sources.
  void retire_source(const std::filesystem::path&);
  /// Waits outside CPU lanes for active work and skips queued projections on cancellation or
  /// failure before propagating the error.
  void drain();
  /// Discards queued work and joins active borrowers before registered recipe and writer owners are
  /// released.
  void retire_attempt() noexcept;

  /// Scopes outstanding writer and recipe borrows to one compile attempt.
  class Attempt final {
  public:
    /// Borrows the pipeline and should be constructed after the owners it protects.
    explicit Attempt(BenchmarkCompilePipeline& owner) : owner_(owner) {}

    /// Retires pending work before earlier-declared borrowed owners are destroyed.
    ~Attempt() { owner_.retire_attempt(); }

    /// Prevents multiple guards from independently retiring the same attempt.
    Attempt(const Attempt&) = delete;
    /// Prevents redirecting cleanup to a different execution owner.
    Attempt& operator=(const Attempt&) = delete;

  private:
    /// References the pipeline whose current attempt must close on scope exit.
    BenchmarkCompilePipeline& owner_;
  };

private:
  struct Impl;
  /// Keeps execution and physical facts available to active callbacks while publication tickets
  /// hold weak references.
  std::shared_ptr<Impl> impl_;
};
}  // namespace mmltk::backend::data::benchmark_internal
