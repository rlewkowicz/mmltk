#pragma once
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <span>
#include <vector>
#include <type_traits>
#include <utility>
#include "backend/data/compiled/compiled_format.h"
#include "backend/imaging/explore/detail/explore_render_cuda_abi.h"
#include "backend/models/rfdetr/contract/augmentation_config.h"
#include "controller/subsystems/explore/explore_render_facts.h"

namespace mmltk::backend::data {
class CompiledDataset;
}

namespace mmltk::controller::explore_detail {
/// Measures actual shared control allocation bytes during synchronous construction. Deallocation
/// never dereferences the measurement destination.
template <class T>
struct GallerySharedAllocator final {
  /// Identifies the allocated element type for standard allocator rebinding.
  using value_type = T;
  /// Borrows the byte counter only while constructing shared ownership.
  std::size_t* result = nullptr;

  /// Charges successful allocations to the supplied synchronous counter.
  explicit GallerySharedAllocator(std::size_t& bytes) noexcept : result(&bytes) {}

  /// Shares the same measurement destination across allocator rebindings.
  template <class U>
  GallerySharedAllocator(const GallerySharedAllocator<U>& source) noexcept
      : result(source.result) {}

  /// Allocates the requested elements and adds their byte cost on success.
  [[nodiscard]] T* allocate(std::size_t count) {
    auto* allocation = std::allocator<T>{}.allocate(count);
    *result += count * sizeof(T);
    return allocation;
  }

  /// Returns storage independently of the construction-time counter lifetime.
  void deallocate(T* allocation, std::size_t count) noexcept {
    std::allocator<T>{}.deallocate(allocation, count);
  }

  /// Compares the allocation measurement destinations.
  bool operator==(const GallerySharedAllocator&) const = default;
};

/// Retains the measured ownership cost alongside the object's deletion operation.
template <class T>
struct GallerySharedDelete final {
  /// Includes object storage and any recorded control allocation in bytes.
  std::size_t bytes = sizeof(T);

  /// Deletes the shared object after its final owner releases it.
  void operator()(const T* value) const noexcept { delete value; }
};

/// Creates shared gallery content with measured object and control allocation bytes.
template <class T, class... Arguments>
[[nodiscard]] std::shared_ptr<T> MakeGalleryShared(Arguments&&... arguments) {
  /// Selects the concrete unqualified type to construct and delete.
  using Value = std::remove_const_t<T>;
  std::size_t control_bytes = 0U;
  std::shared_ptr<T> result{new Value(std::forward<Arguments>(arguments)...),
                            GallerySharedDelete<Value>{},
                            GallerySharedAllocator<std::byte>{control_bytes}};
  std::get_deleter<GallerySharedDelete<Value>>(result)->bytes += control_bytes;
  return result;
}

/// Returns recorded shared bytes, falling back to object size or zero when absent.
template <class T>
[[nodiscard]] std::size_t GallerySharedBytes(const std::shared_ptr<T>& value) noexcept {
  if (!value)
    return 0U;
  const auto* allocation = std::get_deleter<GallerySharedDelete<std::remove_const_t<T>>>(value);
  return allocation ? allocation->bytes : sizeof(T);
}

/// Retains card geometry and annotation data independently of physical input lanes.
struct GalleryTileMeaning final {
  /// Preserves image placement and transformation facts for subsequent draws.
  mmltk::backend::imaging::explore::detail::ExploreRenderCardDescriptorAbi card{};
  /// Holds per-instance descriptors for reconstructing overlays and labels.
  std::vector<mmltk::backend::imaging::explore::detail::ExploreRenderAnnotationDescriptorAbi>
      annotations;
  /// Stores renderer-compatible mask intervals referenced by retained annotations.
  std::vector<mmltk::backend::imaging::explore::detail::ExploreRenderRlePairAbi> runs;
  /// Preserves packed keypoints needed for later skeletal drawing.
  std::vector<mmltk::backend::data::PackedKeypoint> joints;
};

/// Maps changing demand positions onto retained physical cards keyed by image identity. The product
/// pins the backing artifact for the full lifetime of each physical use.
class GalleryThumbnailCache final {
public:
  /// Includes up to four neighboring rows on either side of the viewport.
  static constexpr std::uint32_t kNeighborRows = 4U;
  /// Bounds physical cards by visible capacity and both neighboring row ranges.
  static constexpr std::size_t kMaximumCards =
      (1U + 2U * kNeighborRows) * kExploreVisibleItemCapacity;

  /// Determines whether cached pixels remain reusable across reorder and scrolling.
  struct Identity final {
    /// Borrows the exact compiled artifact retained by the owning product.
    const mmltk::backend::data::CompiledDataset* incarnation = nullptr;
    /// Identifies the browsing dataset associated with these pixels.
    std::uint64_t dataset = 0U;
    /// Distinguishes repeated augmentation draws for the same image.
    std::uint64_t seed = 0U;
    /// Captures the transformation settings used to produce preview pixels.
    mmltk::backend::models::rfdetr::GpuAugmentationConfig augmentation{};
    /// Specifies the side length of each cached thumbnail in pixels.
    std::uint32_t extent = 0U;
    /// Distinguishes transformed imagery from ordinary clean cards.
    bool augmented = false;
    /// Compares all source, transformation and raster identity inputs.
    bool operator==(const Identity&) const noexcept = default;

    /// Accepts retained previews with matching artifact pointer, dataset identity and card extent
    /// until replacement.
    [[nodiscard]] bool SameSource(const Identity& other) const noexcept {
      return incarnation == other.incarnation && dataset == other.dataset && extent == other.extent;
    }
  };

  /// Maps a retained physical thumbnail to its current logical image and banks.
  struct Entry final {
    /// Holds the assigned order position or the maximum value when unassigned.
    std::size_t position = std::numeric_limits<std::size_t>::max();
    /// Identifies the physical compiled image occupying this slot.
    std::uint32_t compiled_index = 0U;
    /// Chooses the clean image bank containing settled pixels.
    std::uint8_t bank = 0U;
    /// Selects the overlay bank independently of clean image placement.
    std::uint8_t semantic_bank = 0U;
    /// Keeps old content drawable while excluding it from current cache hits.
    bool refresh_pending = false;
    /// Shares the retained descriptors needed to interpret and redraw this thumbnail.
    std::shared_ptr<const GalleryTileMeaning> meaning{};
    /// Identifies the native overlay controls reflected by the stored semantic pixels.
    std::uint64_t semantic_identity = 0U;
  };

  /// Counts visible and neighboring entries clipped to the matching population.
  [[nodiscard]] static std::size_t WindowCount(std::size_t matching,
                                               const ExploreViewport&) noexcept;
  /// Returns the first order position after extending backward by available neighbor rows.
  [[nodiscard]] static std::size_t WindowFirst(std::size_t matching,
                                               const ExploreViewport&) noexcept;
  /// Grows bounded storage, flagging compatible previews for refresh and discarding entries when
  /// the source or card extent changes.
  void Configure(std::size_t count, Identity);
  /// Reserves index, rollback and entry capacity without increasing physical slot count.
  void Reserve(std::size_t count);
  /// Snapshots current demand and rejects nested cache update transactions.
  void BeginUpdate();
  /// Discards saved originals while preserving the updated entries.
  void CommitUpdate() noexcept;
  /// Restores touched entries, previous demand mapping and pinning before ending the update.
  void RollbackUpdate() noexcept;
  /// Borrows the original entry for a touched slot or its current value otherwise.
  [[nodiscard]] const Entry& Protected(std::size_t slot) const noexcept;
  /// Chooses the opposite bank from protected incumbent pixels, defaulting to bank zero.
  [[nodiscard]] std::uint8_t WritableBank(std::size_t position,
                                          const GalleryThumbnailCache* incumbent = nullptr,
                                          bool semantic = false) const;
  /// Pins all hits before assigning misses and rejects windows exceeding physical capacity.
  void Admit(std::span<const std::uint32_t>, std::size_t first);
  /// Returns a pinned image's order position or the maximum size value when absent.
  [[nodiscard]] std::size_t Position(std::uint32_t compiled_index) const noexcept;
  /// Measures reserved slot, lookup and rollback storage in bytes.
  [[nodiscard]] std::size_t MetadataBytes() const noexcept;
  /// Drops indexed content and transactions while retaining reusable vector capacity.
  void Clear() noexcept;

  /// Counts physical slots independently of the current demand window.
  [[nodiscard]] std::size_t size() const noexcept { return entries_.size(); }

  /// Reports reserved entry capacity in physical slots.
  [[nodiscard]] std::size_t capacity() const noexcept { return entries_.capacity(); }

  /// Borrows the current thumbnail pixel identity.
  [[nodiscard]] const Identity& identity() const noexcept { return identity_; }

  /// Resolves an admitted order position to its physical cache slot.
  [[nodiscard]] std::size_t Slot(std::size_t position) const noexcept {
    return demand_slots_[position - demand_first_];
  }

  /// Returns the starting pixel row for a valid slot and bank zero or one.
  [[nodiscard]] std::size_t PhysicalRow(std::size_t slot, std::uint8_t bank) const noexcept {
    return (static_cast<std::size_t>(bank) * entries_.size() + slot) * identity_.extent;
  }

  /// Returns a completed entry only when its pixels require no refresh.
  [[nodiscard]] const Entry* Find(std::uint32_t compiled_index) const noexcept;
  /// Includes completed content awaiting preview refresh when looking up an image.
  [[nodiscard]] const Entry* Retained(std::uint32_t compiled_index) const noexcept;

  /// Borrows a physical slot or throws when the index exceeds storage.
  [[nodiscard]] const Entry& Physical(std::size_t slot) const { return entries_.at(slot); }

  /// Restores one original entry and repairs its image lookup chain.
  void Restore(std::size_t slot, Entry entry) noexcept;
  /// Installs completed pixels and retained meaning after validating both bank indices.
  void Complete(std::size_t position, std::uint32_t compiled_index,
                std::shared_ptr<const GalleryTileMeaning>, std::uint64_t semantic_identity,
                std::uint8_t bank = 0U, std::uint8_t semantic_bank = 0U);
  /// Changes overlay identity and bank while requiring retained clean content.
  void UpdateSemantics(std::size_t position, std::uint64_t semantic_identity,
                       std::uint8_t semantic_bank);
  /// Totals metadata and unique shared tile bytes across both caches and their undo records,
  /// rejecting more than twice the maximum card count in extra references.
  [[nodiscard]] std::size_t MeaningBytes(
      const GalleryThumbnailCache* other = nullptr,
      std::span<const std::shared_ptr<const GalleryTileMeaning>> additional_meanings = {}) const;

private:
  /// Governs reuse of physical thumbnail contents across new viewport requests.
  Identity identity_{};
  /// Marks an unused slot, missing lookup or missing rollback index.
  static constexpr std::size_t absent = std::numeric_limits<std::size_t>::max();
  /// Searches the compiled image bucket chain and returns the absent sentinel on failure.
  [[nodiscard]] std::size_t Lookup(std::uint32_t) const noexcept;
  /// Reuses existing image placement or evicts an unpinned slot, failing when exhausted.
  [[nodiscard]] std::size_t Assign(std::uint32_t);
  /// Rebuilds image collision chains after resizing physical entry storage.
  void Reindex();
  /// Captures an entry once before its first mutation during an update.
  void Save(std::size_t);
  /// Unlinks an assigned slot from its current image bucket.
  void Erase(std::size_t) noexcept;
  /// Owns cache metadata indexed by physical thumbnail position.
  std::vector<Entry> entries_;
  /// Holds the first slot in each compiled image lookup chain.
  std::vector<std::size_t> buckets_;
  /// Links colliding physical entries within a lookup bucket.
  std::vector<std::size_t> next_;
  /// Maps successive requested positions to their assigned physical entries.
  std::vector<std::size_t> demand_slots_;
  /// Protects all images in the current demand from eviction.
  std::vector<bool> pinned_;
  /// Offsets order positions into the current demand mapping.
  std::size_t demand_first_ = 0U;
  /// Rotates the starting slot used for unpinned replacement searches.
  std::size_t eviction_ = 0U;

  /// Captures one physical slot's state before a tentative update.
  struct Undo final {
    /// Identifies the physical location to restore during rollback.
    std::size_t slot;
    /// Retains original content and bank identities until settlement.
    Entry entry;
  };

  /// Stores the first saved state for each changed physical entry.
  std::vector<Undo> undo_;
  /// Indexes saved originals by slot to prevent duplicate snapshots.
  std::vector<std::size_t> undo_indices_;
  /// Retains the previous sequence of demand slots during an update.
  std::vector<std::size_t> prior_demand_;
  /// Preserves the order offset needed to restore previous demand.
  std::size_t prior_first_ = 0U;
  /// Restricts original-entry tracking to an active cache transaction.
  bool updating_ = false;
};
}  // namespace mmltk::controller::explore_detail
