#pragma once  // backend.data private implementation boundary
#include "annotations/benchmark_annotations.h"
#include "coconut/inventory/coconut_inventory.h"
#include "compiled/compiled_format.h"
#include "detail/mask_rle_utils.h"
#include "common/types/cancellation_observation.h"
#include <cstddef>
#include <cstdint>
#include <optional>
#include <memory>
#include <memory_resource>
#include <span>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace mmltk::backend::data::benchmark_internal {
struct CoconutRecord;
struct CoconutSegment;

/// Owns native support runs or retains borrowed original runs while accounting only for owned
/// capacity.
class CoconutSupportRuns final {
  /// Updates a workspace's retained byte total across a capacity-changing operation.
  struct Accounting {
    /// Borrows the run owner until accounting is reconciled.
    CoconutSupportRuns& runs;
    /// Captures owned capacity in bytes before mutation.
    std::uint64_t before;

    /// Snapshots the current retained allocation before modifying runs.
    explicit Accounting(CoconutSupportRuns& value) : runs(value), before(value.retained_bytes()) {}

    /// Replaces the prior contribution with the resulting capacity even during unwinding.
    ~Accounting() {
      if (runs.total_)
        *runs.total_ = *runs.total_ - before + runs.retained_bytes();
    }
  };

public:
  /// Uses the supplied memory resource for mutable runs and requires it to outlive their storage.
  CoconutSupportRuns(std::pmr::memory_resource* resource = std::pmr::get_default_resource())
      : owned_(resource) {}

  /// Copies owned runs and shares borrowed custody without attaching the copy to the source's byte
  /// counter.
  CoconutSupportRuns(const CoconutSupportRuns& other)
      : owned_(other.owned_), borrowed_(other.borrowed_), owner_(other.owner_) {}

  /// Copies contents and retained backing while updating the destination's existing accounting.
  CoconutSupportRuns& operator=(const CoconutSupportRuns& other) {
    if (this == &other)
      return *this;
    Accounting accounting(*this);
    owned_ = other.owned_;
    borrowed_ = other.borrowed_;
    owner_ = other.owner_;
    return *this;
  }

  /// Transfers owned and borrowed storage together with the associated byte counter.
  CoconutSupportRuns(CoconutSupportRuns&& other) noexcept
      : owned_(std::move(other.owned_)),
        borrowed_(std::exchange(other.borrowed_, {})),
        owner_(std::move(other.owner_)),
        total_(std::exchange(other.total_, nullptr)) {}

  /// Moves contents and accounting, retiring leftover source capacity when memory resources differ.
  CoconutSupportRuns& operator=(CoconutSupportRuns&& other) {
    if (this == &other)
      return *this;
    auto* transferred = other.total_;
    {
      Accounting destination(*this), source(other);
      owned_ = std::move(other.owned_);
      // Unequal PMR allocators move elements and leave source capacity behind.
      // Retire that allocation before transferring its accounting association.
      std::pmr::vector<RLEPair> retired(other.owned_.get_allocator().resource());
      retired.swap(other.owned_);
      borrowed_ = std::exchange(other.borrowed_, {});
      owner_ = std::move(other.owner_);
    }
    other.account(nullptr);
    account(transferred);
    return *this;
  }

  /// Removes the owned capacity contribution before storage is destroyed.
  ~CoconutSupportRuns() { account(nullptr); }

  /// Transfers retained-byte accounting to a live workspace counter or detaches when passed null.
  void account(std::uint64_t* total) noexcept {
    if (total == total_)
      return;
    if (total_)
      *total_ -= retained_bytes();
    total_ = total;
    if (total_)
      *total_ += retained_bytes();
  }

  /// Borrows the active original or native pair sequence until mutation or destruction.
  [[nodiscard]] std::span<const RLEPair> view() const noexcept {
    return borrowed_.empty() ? std::span<const RLEPair>(owned_) : borrowed_;
  }

  /// Returns the first iterator of the active immutable run sequence.
  [[nodiscard]] auto begin() const noexcept { return view().begin(); }

  /// Returns the exclusive end iterator of the active sequence.
  [[nodiscard]] auto end() const noexcept { return view().end(); }

  /// Borrows the contiguous active run array.
  [[nodiscard]] auto data() const noexcept { return view().data(); }

  /// Counts foreground pairs in the active sequence.
  [[nodiscard]] std::size_t size() const noexcept { return view().size(); }

  /// Returns true when no foreground pairs are active.
  [[nodiscard]] bool empty() const noexcept { return view().empty(); }

  /// Borrows a run at an in-range zero-based position.
  [[nodiscard]] const RLEPair& operator[](std::size_t i) const { return view()[i]; }

  /// Borrows the first run and requires a nonempty sequence.
  [[nodiscard]] const RLEPair& front() const { return view().front(); }

  /// Counts owned run capacity in bytes including cleared storage and excluding borrowed pairs.
  [[nodiscard]] std::uint64_t retained_bytes() const noexcept {
    return owned_.capacity() * sizeof(RLEPair);
  }

  /// Drops borrowed custody and clears native contents while preserving reusable capacity.
  void clear() noexcept {
    owner_.reset();
    borrowed_ = {};
    owned_.clear();
  }

  /// Copies a supplied iterator range into owned storage after releasing any borrowed original.
  template <class Iterator>
  void assign(Iterator begin, Iterator end) {
    Accounting accounting(*this);
    clear();
    owned_.assign(begin, end);
  }

  /// Requires native storage and an ordered nonempty half-open pixel interval, coalescing an
  /// adjacent predecessor.
  void append(std::uint32_t begin, std::uint32_t end) {
    Accounting accounting(*this);
    if (!owned_.empty() && owned_.back().start + owned_.back().length == begin)
      owned_.back().length += end - begin;
    else
      owned_.push_back({begin, end - begin});
  }

  /// Replaces current contents with an immutable span and shared custody that must cover the
  /// supplied range.
  void borrow(std::span<const RLEPair> runs, std::shared_ptr<const void> owner) {
    clear();
    borrowed_ = runs;
    owner_ = std::move(owner);
  }

  /// Exchanges native storage with a compatible-resource vector and releases any borrowed original.
  void replace(std::pmr::vector<RLEPair>& runs) noexcept {
    Accounting accounting(*this);
    owner_.reset();
    borrowed_ = {};
    owned_.swap(runs);
  }

private:
  /// Retains reusable native foreground storage on its memory resource.
  std::pmr::vector<RLEPair> owned_;
  /// References admitted original runs while shared custody is held.
  std::span<const RLEPair> borrowed_;
  /// Keeps the immutable original mapping alive for the borrowed range.
  std::shared_ptr<const void> owner_;
  /// Points to the attached workspace's running capacity total in bytes when present.
  std::uint64_t* total_ = nullptr;
};

/// Tracks one decoded segment's pixel support through optional recovery and overlap removal.
struct CoconutSegmentSupport {
  /// Selects the memory resource for mutable segment runs.
  CoconutSegmentSupport(std::pmr::memory_resource* resource = std::pmr::get_default_resource())
      : runs(resource) {}

  /// Counts foreground pixels after the latest recovery or carve operation.
  std::uint64_t area = 0;
  /// Encloses the current foreground in source pixel coordinates.
  dataset::RowMajorMaskBounds bounds;
  /// Stores native foreground intervals or retains a recovered original mask.
  CoconutSupportRuns runs;
  /// Preserves the matching original box when recovery succeeds.
  std::optional<NormalizedBox> recovered;
  /// Indicates that recovered foreground was removed from this segment.
  bool carved = false;
  /// Controls participation in matching when support decoding found invalid input.
  bool valid = true;
};

/// Shares immutable COCO indexes and physical image lookups among concurrent recovery workspaces.
class CoconutRecoveryOriginals final {
public:
  /// Retains matching train2017 and val2017 indexes with nonempty digests and marks duplicate image
  /// IDs unusable.
  CoconutRecoveryOriginals(const NormalizedAnnotationIndex* train,
                           const NormalizedAnnotationIndex* validation,
                           mmltk::common::concurrency::CancellationObservation cancellation = {});
  /// Requires explicit workspace sharing instead of copying the lookup owner.
  CoconutRecoveryOriginals(const CoconutRecoveryOriginals&) = delete;
  /// Prevents replacing the lookup owner by assignment.
  CoconutRecoveryOriginals& operator=(const CoconutRecoveryOriginals&) = delete;
  /// Borrows the matching original annotation digest or returns empty when unavailable.
  [[nodiscard]] std::string_view identity(CoconutImageNamespace) const noexcept;

private:
  friend class CoconutMaskRecovery;

  /// Retains one split's normalized backing and physical identity lookup together.
  struct Originals {
    /// Owns a shared immutable index view for the accepted COCO split.
    std::optional<NormalizedAnnotationIndex> index;
    /// Maps physical IDs to borrowed headers with null marking a duplicate identity.
    std::unordered_map<std::uint64_t, const NormalizedImage*> images;
  };

  /// Borrows the matching COCO lookup or returns null for absent or unsupported namespaces.
  [[nodiscard]] const Originals* originals(CoconutImageNamespace source) const noexcept;

  /// Restricts shared lookup construction to authorized recovery workspaces.
  struct Share {};

  /// Retains both immutable lookups independently of the source facade's lifetime.
  CoconutRecoveryOriginals(const CoconutRecoveryOriginals& other, Share)
      : train_(other.train_), validation_(other.validation_) {}

  /// Keeps the admitted training index and lookup available to all borrowers.
  std::shared_ptr<const Originals> train_;
  /// Keeps the admitted validation index and lookup available to all borrowers.
  std::shared_ptr<const Originals> validation_;
};

/// Provides reusable mutable recovery scratch for one synchronous importer.
class CoconutMaskRecovery final {
public:
  /// Requires a valid thing segment and support with zero area and no explicit box.
  [[nodiscard]] static bool eligible_dropped(const CoconutSegment&,
                                             const CoconutSegmentSupport&) noexcept;

  /// Shares immutable original lookups while starting with separate mutable state.
  explicit CoconutMaskRecovery(const CoconutRecoveryOriginals& originals)
      : originals_(originals, CoconutRecoveryOriginals::Share{}) {}

  /// Disables copying of importer-specific scratch.
  CoconutMaskRecovery(const CoconutMaskRecovery&) = delete;
  /// Prevents reassignment of the bound original lookups and scratch.
  CoconutMaskRecovery& operator=(const CoconutMaskRecovery&) = delete;
  /// Creates independent mutable scratch sharing the same retained originals.
  [[nodiscard]] std::unique_ptr<CoconutMaskRecovery> make_workspace() const;
  /// Borrows the original split digest or returns empty if no original applies.
  [[nodiscard]] std::string_view original_identity(CoconutImageNamespace source) const noexcept;
  /// Estimates peak scratch bytes from admitted image and box endpoints without visiting original
  /// run payloads.
  [[nodiscard]] std::uint64_t workspace_bytes(const CoconutRecord&) const;
  /// Totals retained scratch capacities in bytes excluding shared original storage.
  [[nodiscard]] std::uint64_t retained_bytes() const noexcept;
  /// Releases reusable scratch before the input owner's resource allowance expires.
  void retire_scratch() noexcept;
  /// Replaces scratch with empty buffers backed by a resource that must outlive their use.
  void prepare(std::pmr::memory_resource*);
  /// Appends deterministic matches from unambiguous groups and carves recovered pixels from native
  /// thing masks in place, skipping unavailable or incompatible originals.
  void apply(CoconutImageNamespace source, const CoconutRecord& record, std::uint32_t width,
             std::uint32_t height, std::span<CoconutSegmentSupport> support,
             CoconutRecoveryImage& facts,
             mmltk::common::concurrency::CancellationObservation cancellation = {});

private:
  /// Observes cancellation during original-mask validation and intersection work.
  using Cancellation = mmltk::common::concurrency::CancellationObservation;
  /// Groups source objects by category, crowd flag and ignore flag.
  using GroupKey = std::tuple<std::uint64_t, bool, bool>;

  /// Associates an original detection with its validated support and possible dropped group.
  struct Candidate {
    /// Borrows an original box from retained normalized storage.
    const NormalizedBox* box = nullptr;
    /// Borrows validated foreground pairs from the original index.
    std::span<const RLEPair> runs{};
    /// Encloses the candidate's foreground pixels for intersection filtering.
    dataset::RowMajorMaskBounds bounds{};
    /// Indexes the matching category and flag group.
    std::size_t group = 0;
    /// Counts foreground pixels across the validated original runs.
    std::uint64_t area = 0;
  };

  /// Describes a contiguous set of compatible segments with dropped entries first.
  struct Group {
    /// Requires category, crowd and ignore status to match the original detection.
    GroupKey key;
    /// Marks the first position in the sorted segment ordinal array.
    std::size_t begin = 0;
    /// Counts missing segments at the start of the group.
    std::size_t dropped = 0;
    /// Marks the exclusive position following the group.
    std::size_t end = 0;
    /// Counts original boxes available for a one-to-one group match.
    std::size_t candidate_count = 0;
  };

  /// Requires identified and categorized mask data, valid geometry and ordered in-bounds runs,
  /// accumulating bounds and area.
  [[nodiscard]] static bool candidate_mask(const NormalizedAnnotationIndex& index,
                                           std::uint32_t width, std::uint32_t height,
                                           Candidate& candidate, Cancellation cancellation);
  /// Tests for shared foreground pixels using bounds rejection followed by an ordered run scan.
  [[nodiscard]] static bool intersects(const CoconutSegmentSupport& support,
                                       const Candidate& candidate, Cancellation cancellation);
  /// Keeps shared lookup storage alive independently of the original input owner.
  const CoconutRecoveryOriginals originals_;

  /// Retains per-image buffer capacity while discarding all prior matching keys on reuse.
  struct Workspace {
    /// Partitions eligible segment positions by matching category and flags.
    std::pmr::vector<Group> groups;
    /// Orders source positions by group with missing masks first in segment ID order.
    std::pmr::vector<std::size_t> ordinals;
    /// Collects candidate originals for groups containing dropped masks.
    std::pmr::vector<Candidate> candidates;
    /// Marks originals already matched uniquely to surviving native segments.
    std::pmr::vector<std::uint8_t> represented;
    /// Borrows unmatched candidates sorted by annotation ID for deterministic assignment.
    std::pmr::vector<const Candidate*> remaining;
    /// Collects original annotation IDs for duplicate detection within a group.
    std::pmr::vector<std::uint64_t> identities;

    /// Tracks one sorted original mask during a multiway foreground union.
    struct Cursor {
      /// Borrows the original's ordered pairs without flattening them into another array.
      std::span<const RLEPair> runs;
      /// Indexes the first pair still awaiting union.
      std::size_t next = 0;
    };

    /// Holds merge cursors for recovered originals, bypassing heap work for one mask.
    std::pmr::vector<Cursor> merge;
    /// Collects the union of recovered foreground for carving native supports.
    std::pmr::vector<RLEPair> combined;
    /// Accumulates the remaining intervals of one carved segment before exchanging buffers.
    std::pmr::vector<RLEPair> scratch;

    /// Binds every reusable scratch vector to the same caller-supplied memory resource.
    explicit Workspace(std::pmr::memory_resource* resource)
        : groups(resource),
          ordinals(resource),
          candidates(resource),
          represented(resource),
          remaining(resource),
          identities(resource),
          merge(resource),
          combined(resource),
          scratch(resource) {}
  };

  /// Owns optional scratch allocated on preparation or first use and released at retirement.
  std::optional<Workspace> workspace_;
};
}  // namespace mmltk::backend::data::benchmark_internal
