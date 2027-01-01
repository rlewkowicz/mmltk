#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>
#include "gallery_thumbnail_cache.h"
#include "controller/subsystems/explore/explore_render_facts.h"
#include "frameworks/gpu/image/image_types.h"
#include "frameworks/gpu/image/image_workspace.h"

/// Groups infrastructure for Explore image streaming, storage and publication.
namespace mmltk::controller::explore_detail {
/// Tracks per-allocation card contents while the image pool controls storage and reader custody.
class GalleryAtlas final {
public:
  /// Validates paired planes and starts a circular layout for this specific allocation.
  [[nodiscard]] ExploreAtlasLayout Begin(mmltk::frameworks::gpu::ImagePlaneView clean,
                                         mmltk::frameworks::gpu::ImagePlaneView semantic,
                                         const ExploreViewport&,
                                         const GalleryThumbnailCache::Identity&);
  /// Maps a logical card offset to its physical cell in the active atlas.
  [[nodiscard]] std::size_t Physical(std::size_t logical) const noexcept;
  /// Checks nonplaceholder pixels against both retained tile meaning and overlay identity.
  [[nodiscard]] bool Contains(std::size_t physical,
                              const std::shared_ptr<const GalleryTileMeaning>&,
                              std::uint64_t semantic_identity) const;
  /// Checks retained clean content independently of semantic overlay changes.
  [[nodiscard]] bool ContainsClean(std::size_t physical,
                                   const std::shared_ptr<const GalleryTileMeaning>&) const;
  /// Matches a valid unoccupied cell with the requested placeholder status.
  [[nodiscard]] bool Empty(std::size_t physical, bool placeholder) const;
  /// Invalidates previous cell meaning before any potentially failing GPU write.
  void Touch(std::size_t physical);
  /// Records a fully submitted cell for commitment after physical completion.
  void Stage(std::size_t physical, std::shared_ptr<const GalleryTileMeaning> = {},
             std::uint64_t semantic_identity = 0U, bool placeholder = false);
  /// Installs staged cell descriptions and the settled product revision.
  void Commit() noexcept;
  /// Drops pending descriptions while leaving touched cells invalidated.
  void Rollback() noexcept;
  /// Clears cell evidence for the supplied allocation owner before incompatible reuse.
  void Invalidate(mmltk::frameworks::gpu::ImageAllocation) noexcept;
  /// Discards every tracked allocation and resets atlas geometry.
  void Clear() noexcept;

  /// Borrows the most recently established physical row mapping.
  [[nodiscard]] const ExploreAtlasLayout& layout() const noexcept { return layout_; }

  /// Counts reserved cell, staged write and coverage storage in bytes.
  [[nodiscard]] std::size_t MetadataBytes() const noexcept;
  /// Copies retained and staged tile references into bounded storage or throws on exhaustion.
  [[nodiscard]] std::size_t AppendMeanings(
      std::span<std::shared_ptr<const GalleryTileMeaning>>) const;
  /// Returns borrowed damage rectangles against the active allocation's previous revision.
  [[nodiscard]] mmltk::frameworks::gpu::ImageWorkspaceCoverage WorkspaceCoverage(
      const mmltk::frameworks::gpu::ImageWorkspaceObservation&);

private:
  /// Records what a single physical card position can safely reuse.
  struct Cell final {
    /// Shares the exact tile content associated with this cell.
    std::shared_ptr<const GalleryTileMeaning> meaning;
    /// Identifies the native overlay baked into its semantic pixels.
    std::uint64_t semantics = 0U;
    /// Indicates that content has been established since the last invalidation.
    bool valid = false;
    /// Distinguishes a temporary loading card from a deliberately blank cell.
    bool placeholder = false;
  };

  /// Associates a clean and semantic allocation pair with its own content directory.
  struct Allocation final {
    /// Identifies the receiver owner and clean storage backing this layout.
    mmltk::frameworks::gpu::ImageAllocation clean{};
    /// Detects replacement of the corresponding overlay storage.
    mmltk::frameworks::gpu::ImageAllocation semantic{};
    /// Records the dataset and augmentation inputs that produced reusable clean cards.
    GalleryThumbnailCache::Identity pixels{};
    /// Counts square card positions across each physical atlas row.
    std::uint32_t columns = 0U;
    /// Defines the circular row capacity of the underlying allocation.
    std::uint32_t rows = 0U;
    /// Advances when changed source or geometry invalidates cell placement.
    std::uint64_t layout_generation = 0U;
    /// Names the settled product used as the next damage baseline.
    std::uint64_t revision = 0U;
    /// Indexes reusable contents by physical card position.
    std::vector<Cell> cells;
  };

  /// Stages one submitted pixel update until receiver work settles.
  struct Write final {
    /// Selects the exact allocation-local cell affected by submission.
    std::size_t physical;
    /// Holds replacement content evidence pending successful completion.
    Cell cell;
  };

  /// Keeps three separate directories for the bounded receiver pool.
  std::array<Allocation, 3U> allocations_{};
  /// Borrows the directory selected by the current atlas operation.
  Allocation* active_ = nullptr;
  /// Records the observed product revision awaiting successful commitment.
  std::uint64_t pending_revision_ = 0U;
  /// Stores the circular row mapping for logical card placement.
  ExploreAtlasLayout layout_{};
  /// Retains submitted descriptions until commit or rollback.
  std::vector<Write> writes_;
  /// Owns the damage region storage borrowed by workspace finalization.
  std::vector<mmltk::frameworks::gpu::ImageWorkspaceRegion> coverage_;
};
}  // namespace mmltk::controller::explore_detail
