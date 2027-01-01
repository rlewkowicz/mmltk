#pragma once
#include "pipeline/detail/benchmark_trace.h"
#include "coconut_input.h"
#include "coconut/annotations/coconut_annotations.h"
#include "coconut_staging.h"
#include "compile_execution.h"
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mmltk::backend::data::benchmark_internal {
class BenchmarkArchive;
class CoconutParquetMetadata;
class CoconutNativeImage;

/// Locates a Parquet group within retained row and segment order.
struct CoconutRecordGroup {
  /// Indexes the first image record of the group in the complete source.
  std::uint64_t first_row = 0;
  /// Counts rows declared for this group by the footer.
  std::uint64_t rows = 0;
  /// Offsets local segment positions by preceding groups when known.
  std::uint64_t first_segment = 0;
  /// Counts parsed segments contributing to the next group's prefix.
  std::uint64_t segments = 0;
};

/// Retains source annotations and native products across discovery, retries and ordered assembly.
class CoconutAnnotationRecords final {
public:
  /// Tracks one row from metadata admission through optional native image retention.
  class Row final {
  public:
    /// Borrows the row's current annotation record.
    [[nodiscard]] const CoconutRecord& record() const noexcept { return record_; }

    /// Reports whether image metadata has been admitted even if segments remain outstanding.
    [[nodiscard]] bool metadata_ready() const noexcept { return state_ != State::Unparsed; }

    /// Returns the joined JSON image position when one was resolved.
    [[nodiscard]] std::optional<std::size_t> image_join() const noexcept { return image_join_; }

    /// Reports whether both image and segment metadata are available.
    [[nodiscard]] bool complete() const noexcept { return state_ == State::Complete; }

    /// Returns the first segment position with any known group prefix applied.
    [[nodiscard]] std::uint64_t segment_ordinal() const noexcept { return segment_ordinal_; }

    /// Indicates whether all preceding group extents were known during rebasing.
    [[nodiscard]] bool segment_ordinal_complete() const noexcept {
      return segment_ordinal_complete_;
    }

    /// Borrows the retained native product handle, which may be empty.
    [[nodiscard]] const std::shared_ptr<const CoconutNativeImage>& native() const noexcept {
      return native_;
    }

  private:
    friend class CoconutAnnotationRecords;
    /// Separates empty slots from metadata-only and fully parsed rows.
    enum class State {
      /// Reserves a position whose image metadata has not been read.
      Unparsed,
      /// Allows membership processing before segment projection completes.
      Metadata,
      /// Permits attaching a normalized image to the parsed record.
      Complete
    };
    /// Owns parsed metadata and any staged immutable segment storage.
    CoconutRecord record_;
    /// Records the furthest completed parsing stage for idempotent admission.
    State state_ = State::Unparsed;
    /// Stores canonical placement separately from immutable group-local segment offsets.
    std::uint64_t segment_ordinal_ = 0;
    /// Remains true while all earlier groups provide enough information to place this row's
    /// segments.
    bool segment_ordinal_complete_ = true;
    /// Retains the JSON image table match for uniqueness checks.
    std::optional<std::size_t> image_join_;
    /// Shares the finished native image while its source generation remains reusable.
    std::shared_ptr<const CoconutNativeImage> native_;
  };

  /// Releases parsed rows, input generations, staging and inventories and clears completion state.
  void discard() noexcept;

  /// Grows retained row slots and invalidates sealed prefixes, rejecting any attempt to shrink.
  void resize(std::size_t count) {
    const std::lock_guard lock(rows_mutex_);
    if (count < rows_.size())
      throw std::logic_error("cannot shrink admitted annotation rows");
    if (count != rows_.size()) {
      rows_.resize(count);
      prefixes_sealed_ = false;
    }
  }

  /// Returns the number of allocated record positions including unparsed slots.
  [[nodiscard]] std::size_t size() const noexcept { return rows_.size(); }

  /// Borrows a bounds-checked row until removal or reordering changes its identity.
  [[nodiscard]] const Row& row(std::size_t i) const {
    const std::lock_guard lock(rows_mutex_);
    return rows_.at(i);
  }

  /// Borrows the parsed record at a checked position.
  [[nodiscard]] const CoconutRecord& record(std::size_t i) const { return row(i).record(); }

  /// Borrows the complete ordered slot collection including incomplete rows.
  [[nodiscard]] const std::deque<Row>& rows() const noexcept { return rows_; }

  /// Installs image metadata once at an existing position and preserves previously admitted data.
  void admit_metadata(std::size_t, CoconutRecord);
  /// Completes an admitted metadata row with owned segments and a local offset, rejecting an
  /// unparsed slot.
  void admit_segments(std::size_t, std::vector<CoconutSegment>, std::uint64_t local_ordinal);
  /// Transfers a complete ordered set of records into new slots and marks the document complete.
  void adopt(std::vector<CoconutRecord>);
  /// Moves a row's mutable segment metadata into shared immutable staging on demand.
  void stage_segments(std::size_t, detail::CompileExecution* = nullptr,
                      detail::FileWorkQueue* = nullptr, const CompileAllowance& = {});
  /// Installs a complete JSON annotation and optional image join unless already complete.
  void admit_json(std::size_t, CoconutRecord, std::optional<std::size_t> = {});
  /// Sets a JSON segment prefix and rejects a changed position after native publication.
  void json_prefix(std::size_t, std::uint64_t);
  /// Validates complete unique ordinals before sorting XL rows by physical stem and returns the
  /// old-to-new permutation.
  [[nodiscard]] std::vector<std::size_t> seal_xlarge_order();
  /// Retains or clears a native result at a checked position, requiring complete annotations for
  /// nonempty products.
  void native(std::size_t, std::shared_ptr<const CoconutNativeImage>);
  /// Drops native image references while keeping admitted source metadata.
  void retire_native() noexcept;
  /// Seals canonical placement once after Parquet groups settle, preserving local offsets and
  /// marking unknown prefixes after incomplete groups.
  void rebase_parquet_segments();
  /// Shares the opened archive and generation-specific mask locators across passes.
  std::shared_ptr<BenchmarkArchive> archive;
  /// Retains opened shard metadata and immutable column projections for reuse.
  std::shared_ptr<CoconutParquetMetadata> parquet;
  /// Stores footer extents and segment counts in canonical Parquet order.
  std::vector<CoconutRecordGroup> groups;
  /// Retains membership components for reuse during subsequent label assembly.
  std::vector<CoconutComponent> inventories;
  /// Binds all retained rows to a pinned input generation and triggers discard on change.
  std::string identity;
  /// Selects the directory used for immutable row and mask staging.
  std::filesystem::path staging_directory;
  /// Borrows the optional pipeline storage pool for staged allocations.
  detail::StorageReservationPool* storage = nullptr;
  /// Shares the mapped block allocator used by segment metadata and native products.
  std::shared_ptr<CoconutStaging> staging;
  /// Marks a fully traversed document whose records can be reused without another discovery pass.
  bool document_complete = false;

private:
  /// Serializes slot growth, checked lookup and native product assignment.
  mutable std::mutex rows_mutex_;
  /// Keeps retained row objects addressable as new positions are appended.
  std::deque<Row> rows_;
  /// Prevents repeated addition of group prefixes after placement is finalized.
  bool prefixes_sealed_ = false;
};

/// Lends encoded mask input or a membership observation to the row consumer.
struct CoconutAnnotationInput {
  /// Borrows the encoded PNG bytes, possibly empty for metadata or unavailable input.
  std::span<const std::uint8_t> png{};
  /// Retains staged bytes or the complete Arrow batch and allocator after the forward reader
  /// closes. Production bounds the number of outstanding borrowers.
  std::shared_ptr<const void> backing{};
  /// Reports retained input bytes, covering the entire shared pool for an Arrow borrower.
  std::uint64_t live_bytes = 0;
  /// Marks an image metadata observation preceding payload consumption.
  bool membership = false;
  /// Allows synchronous admission to release idle decoder custody before waiting for scratch and
  /// must never escape into queued work.
  std::function<void()> retire_projection{};
  /// Registers a consumer completion with the source controller during the synchronous handoff.
  std::function<void(CompileExecution::Completion)> admitted{};
};

/// Receives a group and borrowed row input and must retain backing until all dependent work
/// completes.
using CoconutRecordConsumer =
    std::function<void(std::size_t group, const CoconutRecord&, const CoconutAnnotationInput&)>;
/// Projects bounded Parquet batches into canonical source positions using retained rows and
/// requires a file service for scheduled execution.
void read_coconut_parquet(
    std::span<const std::filesystem::path> shards, const CoconutImportLimits& limits,
    mmltk::common::concurrency::CancellationObservation cancellation,
    const CoconutRecordConsumer& consumer, bool metadata_only = false,
    detail::CompileExecution* execution = nullptr, detail::FileWorkQueue* files = nullptr,
    const std::function<void()>& settle_consumers = {}, const CompileAllowance& parent = {},
    CoconutAnnotationRecords* retained = nullptr,
    const std::function<bool(const CoconutRecord&)>& reusable_native = {},
    const std::function<bool(const CoconutRecord&, std::span<const std::uint8_t>)>& stage_input =
        {},
    const BenchmarkTraceSink& trace = {});

/// Adds an execution notification to a snapshot whose generation independently determines original
/// input validity.
struct CoconutOriginalReadiness : CoconutOriginalInput {
  /// Signals replacement, failure or retirement of the captured generation.
  detail::CompileExecution::Completion changed;

  /// Retains optional original data, terminal state, generation and the next-change completion
  /// together.
  CoconutOriginalReadiness(std::shared_ptr<const CoconutRecoveryOriginals> value = {},
                           bool complete = false, std::uint64_t version = 0,
                           detail::CompileExecution::Completion next = {})
      : CoconutOriginalInput{std::move(value), complete, version}, changed(std::move(next)) {}
};

/// Probes or waits for one namespace's original snapshot with support for retiring a waiting
/// consumer.
using CoconutOriginalProvider =
    std::function<CoconutOriginalReadiness(CoconutImageNamespace, bool wait, std::stop_token)>;
/// Identifies the source preparation unit counted independently of normalized output.
enum class CoconutPreparationStage : std::uint8_t {
  /// Counts archive members reached during discovery.
  Archive,
  /// Counts image metadata rows read from the source.
  Images,
  /// Counts annotation records parsed before final label settlement.
  Annotations,
  /// Counts physical membership rows settled during metadata-only import.
  Membership
};

/// Configures a complete or explicitly partial import of one pinned release generation.
struct CoconutImportRequest {
  /// Borrows the optional pipeline for charged work, staging and early label publication.
  BenchmarkCompilePipeline* execution = nullptr;
  /// Carries source lifecycle capacity into archive and Parquet admission.
  CompileAllowance parent_allowance;
  /// Selects the release's physical namespaces and parsing format.
  CoconutEdition edition = CoconutEdition::Base;
  /// Pins a nonempty input generation and discards retained state when the identity changes.
  std::string input_identity;
  /// Requests membership without producing normalized mask labels.
  bool metadata_only = false;
  /// Allows completed rows to survive structural source failures or missing payloads.
  bool accept_partial = false;
  /// Rejects invalid physical identities locally while leaving required payload failures eligible
  /// for repair.
  bool reject_invalid_identities = false;
  /// Requires partial admission and seals already completed native rows after terminal failure
  /// without reopening input.
  bool finish_retained = false;
  /// Shares reusable row state across passes and retries of the same input generation.
  std::shared_ptr<CoconutAnnotationRecords> records;
  /// Borrows namespaces whose membership is already retained and need not be rebuilt.
  std::span<const CoconutImageNamespace> retained_sources;
  /// Borrows normalized components available for exact physical-image reuse.
  std::span<const CoconutComponent> reusable_images;
  /// Lists ordered Parquet artifacts required by COCO training or relabeled validation editions.
  std::vector<std::filesystem::path> parquet_shards;
  /// Names the external panoptic JSON document when separate from the mask archive.
  std::filesystem::path annotation_json;
  /// Names the archive containing panoptic PNGs and any embedded XL information records.
  std::filesystem::path mask_archive;
  /// Selects the directory for staged native data and sealed inventory evidence.
  std::filesystem::path inventory_directory;
  /// Borrows the required physical membership owner for identity and generation checks.
  const CoconutPhysicalMembership* physical_membership = nullptr;
  /// Borrows synchronous recovery state whose owner and original indexes must outlive import.
  CoconutMaskRecovery* recovery = nullptr;
  /// Supplies current original snapshots and generation notifications for deferred recovery.
  CoconutOriginalProvider originals;
  /// Checks complete input against this offered row count or derives it from all records when zero.
  std::uint64_t expected_rows = 0;
  /// Sets bounds on encoded masks, pixel dimensions and segment counts.
  CoconutImportLimits limits;
  /// Observes cancellation during discovery, normalization, recovery and assembly.
  mmltk::common::concurrency::CancellationObservation cancellation;
  /// Receives cumulative settled row counts starting at zero.
  std::function<void(std::uint64_t)> progress;
  /// Releases source I/O custody once immutable products own consumed input, before independent
  /// recovery settles.
  std::function<void()> input_finished;
  /// Receives bounded preparation counts by stage independently of normalized row completion.
  std::function<void(CoconutPreparationStage, std::uint64_t)> preparation_progress;
  /// Receives canonical membership before recovery settles when possible or after assembly
  /// otherwise.
  std::function<void(std::vector<CoconutComponent>)> membership_ready;
  /// Settles newly discarded object diagnostics at image completion, excluding metadata, reused
  /// images and recovery omissions.
  std::function<void()> image_terminal;
  /// Receives the source error before permitted partial settlement.
  std::function<void(std::string_view)> rejected_input;
  /// Observes borrowed discarded-object details synchronously for reporting without deciding image
  /// admission.
  std::function<void(const CoconutPhysicalImage&, const CoconutRecord&, const CoconutSegment&,
                     std::string_view, std::uint32_t recovery_policy)>
      rejected_object;
  /// Receives optional costs, progress boundaries and native staging diagnostics.
  BenchmarkTraceSink trace;
};

/// Discovers mask locators while external JSON is pending, returning the same paused archive at
/// exhaustion or a stop request.
[[nodiscard]] std::shared_ptr<BenchmarkArchive> discover_coconut_masks(const CoconutImportRequest&,
                                                                       std::stop_token);
/// Processes every offered record for the pinned edition and validates complete counts unless
/// partial settlement was explicitly requested.
[[nodiscard]] std::vector<CoconutComponent> import_coconut_annotations(
    const CoconutImportRequest& request);
}  // namespace mmltk::backend::data::benchmark_internal
