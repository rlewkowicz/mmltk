module;
#include <algorithm>
#include <array>
#include "backend/imaging/raster/image_containment.h"
#include <cstddef>
#include <cstdint>
#include "detail/explore_render_cuda_abi.h"
#include "explore_render_storage.h"
#include "backend/data/compiled/compiled_format.h"
/// Patch caller-owned device targets using bounded descriptors. The caller owns streams, storage
/// and completion.
export module mmltk.backend.imaging.explore.explore_render_core;
import mmltk.backend.imaging.explore.compiled_explore_store;

export namespace mmltk::backend::imaging::explore {
// The core is deliberately a value-only CUDA boundary. All descriptors are
// bounded, device-resident views supplied by the physical owner; the core
// patches a persistent atlas or selected target but does not open files,
// allocate storage, own streams, or retain completion state.
/// Maximum class records supported by the compiled dataset vocabulary.
inline constexpr std::size_t kExploreRenderClassCapacity = mmltk::backend::data::MAX_CLASSES;
/// Upper bound on compact card descriptors per atlas submission.
inline constexpr std::size_t kExploreRenderCardCapacity = 256U;
/// Maximum simultaneous patches matched to viewport work capacity.
inline constexpr std::size_t kExploreRenderTileCapacity = kExploreWorkCapacity;
/// Maximum projected instances accepted per render.
inline constexpr std::size_t kExploreRenderAnnotationCapacity = 4096U;
/// Ceiling on packed joint slots in render scratch.
inline constexpr std::size_t kExploreRenderJointCapacity = 32768U;
/// Ceiling on class skeleton connections in render scratch.
inline constexpr std::size_t kExploreRenderEdgeCapacity = 256U * 512U;
/// Maximum foreground intervals addressable per render.
inline constexpr std::size_t kExploreRenderRleCapacity = 1U << 22U;
/// Describe the source crop and contained image for one atlas entry.
using ExploreRenderCardDescriptor = detail::ExploreRenderCardDescriptorAbi;
/// Locate an instance and its mask and keypoint spans.
using ExploreRenderAnnotationDescriptor = detail::ExploreRenderAnnotationDescriptorAbi;
/// Group class visibility, drawing color and skeleton edges.
using ExploreRenderClassDescriptor = detail::ExploreRenderClassDescriptorAbi;
/// Pixel rectangle fitting an image within the card.
using ExploreContainRect = mmltk::backend::imaging::raster::ImageContainRect;

/// Fit an image into a square of the given pixel extent while preserving aspect.
[[nodiscard]] inline ExploreContainRect make_explore_contain_rect(std::uint32_t width,
                                                                  std::uint32_t height,
                                                                  std::uint32_t extent) noexcept {
  return mmltk::backend::imaging::raster::contain_image(width, height, extent, extent);
}

/// Clip full-canvas normalized edges to a nonempty crop and map them to local card pixels for
/// captions and diagnostics.
[[nodiscard]] inline std::array<float, 4U> project_explore_card_box(
    const ExploreRenderCardDescriptor& card,
    const ExploreRenderAnnotationDescriptor& annotation) noexcept {
  std::array<float, 4U> box{};
  for (std::size_t index = 0U; index != box.size(); ++index) {
    const bool horizontal = index % 2U == 0U;
    const float source = static_cast<float>(horizontal ? card.source_width : card.source_height);
    const float origin = static_cast<float>(horizontal ? card.crop_x : card.crop_y) / source;
    const float extent =
        static_cast<float>(horizontal ? card.crop_width : card.crop_height) / source;
    const float normalized = std::clamp((annotation.box_xyxy[index] - origin) / extent, 0.0F, 1.0F);
    box[index] = static_cast<float>(horizontal ? card.image_x : card.image_y) +
                 normalized * static_cast<float>(horizontal ? card.image_width : card.image_height);
  }
  return box;
}

/// Identify an independently patchable region whose generation remains valid through lane
/// completion.
using ExploreRenderTileDescriptor = detail::ExploreRenderTileDescriptorAbi;
/// Borrow a pitched destination with four channels per pixel.
using ExploreRenderTargetView = detail::ExploreRenderTargetViewAbi;

/// Borrow device descriptors and their capacities until all submitted work completes.
struct ExploreRenderScratchView final {
  /// Device array of compact thumbnail records.
  const ExploreRenderCardDescriptor* cards = nullptr;
  /// Number of allocated card slots.
  std::uint32_t card_capacity = 0U;
  /// Device array of instance geometry.
  const ExploreRenderAnnotationDescriptor* annotations = nullptr;
  /// Number of allocated instance slots.
  std::uint32_t annotation_capacity = 0U;
  /// Compiled foreground pairs borrowed for exact mask lookup.
  const mmltk::backend::data::RLEPair* rle_pairs = nullptr;
  /// Allocated pair count across all instances.
  std::uint32_t rle_capacity = 0U;
  /// Device array of packed pose landmarks.
  const mmltk::backend::data::PackedKeypoint* joints = nullptr;
  /// Number of allocated keypoint slots.
  std::uint32_t joint_capacity = 0U;
  /// Device array of class-specific landmark connections.
  const detail::ExploreRenderEdgeAbi* edges = nullptr;
  /// Number of allocated connection records.
  std::uint32_t edge_capacity = 0U;
  /// Device palette and visibility table.
  const ExploreRenderClassDescriptor* classes = nullptr;
  /// Number of allocated class slots.
  std::uint32_t class_capacity = 0U;
  /// Device patch list required for atlas rendering.
  const ExploreRenderTileDescriptor* tiles = nullptr;
  /// Number of allocated patch descriptors.
  std::uint32_t tile_capacity = 0U;

  /// Require card and instance pointers and backing for nonzero optional semantic capacities. Tile
  /// validation is separate.
  [[nodiscard]] bool valid() const noexcept {
    return cards != nullptr && annotations != nullptr &&
           (rle_pairs != nullptr || rle_capacity == 0U) &&
           (joints != nullptr || joint_capacity == 0U) &&
           (edges != nullptr || edge_capacity == 0U) &&
           (classes != nullptr || class_capacity == 0U);
  }
};

/// Bound the launch by the largest tile and current viewport identity.
using ExploreRenderTileBatchView = detail::ExploreRenderTileBatchViewAbi;

/// Require storage, nonzero dimensions and generation, and a positive count within every tile
/// limit.
[[nodiscard]] inline bool valid_tile_batch(const ExploreRenderTileBatchView& tiles,
                                           const ExploreRenderScratchView& scratch) noexcept {
  return tiles.tile_count != 0U && tiles.tile_count <= kExploreRenderTileCapacity &&
         tiles.tile_count <= tiles.tile_capacity && tiles.tile_count <= scratch.tile_capacity &&
         scratch.tiles != nullptr && tiles.max_tile_width != 0U && tiles.max_tile_height != 0U &&
         tiles.viewport_generation != 0U;
}

/// Reuse geometry across clean and semantic submissions with independent overlay flags.
using ExploreRenderSemanticView = detail::ExploreRenderSemanticViewAbi;
/// Index the compact card batch independently of retained atlas positions.
using ExploreRenderAtlasView = detail::ExploreRenderAtlasViewAbi;
/// Select the full-canvas source crop for a detail render.
using ExploreRenderDetailView = detail::ExploreRenderDetailViewAbi;
/// Specify expected content and semantic regions against a retained clean copy.
using ExploreRenderedCardProbe = detail::ExploreRenderedCardProbeAbi;
/// Sample matching relative locations across clean, semantic and reference surfaces.
using ExploreRenderedCardSampleGrid = detail::ExploreRenderedCardSampleGridAbi;
/// Queue disjoint atlas patches on a nonzero stream, skipping stale generations. Placeholder tiles
/// need no source card. A placeholder writes deterministic pixels without reading filter data.
[[nodiscard]] ExploreStorageStatus render_explore_atlas_tiles(
    const ExploreRenderAtlasView& view, const ExploreRenderTileBatchView& tiles,
    const ExploreRenderSemanticView& semantics, const ExploreRenderScratchView& scratch,
    const ExploreRenderTargetView& target, std::uintptr_t stream,
    detail::ExploreRenderDemand demand = {}) noexcept;
/// Queue a contained crop on a nonzero stream. Invalid views or insufficient semantic storage
/// return an error status.
[[nodiscard]] ExploreStorageStatus render_explore_detail(
    const ExploreRenderDetailView& view, const ExploreRenderSemanticView& semantics,
    const ExploreRenderScratchView& scratch, const ExploreRenderTargetView& target,
    std::uintptr_t stream, detail::ExploreRenderDemand demand = {}) noexcept;
/// Add the number of nontransparent pixels to a device counter the caller clears and transfers.
[[nodiscard]] ExploreStorageStatus count_explore_nonzero_alpha(
    const ExploreRenderTargetView& target, std::uint64_t* device_count,
    std::uintptr_t stream) noexcept;
/// Add a deterministic position-sensitive pixel sum to a caller-owned device word for diagnostics.
[[nodiscard]] ExploreStorageStatus checksum_explore_pixels(const ExploreRenderTargetView& target,
                                                           std::uint64_t* device_checksum,
                                                           std::uintptr_t stream) noexcept;
/// Accumulate five counts in order for nonblack content, matching padding, nontransparent box edges
/// and interior, and reference-matching transitions. Require equal image sizes and a box at least
/// three pixels per side. The caller owns the device counters and retains the reference image.
[[nodiscard]] ExploreStorageStatus probe_explore_rendered_card(
    const ExploreRenderTargetView& clean, const ExploreRenderTargetView& semantic,
    const ExploreRenderedCardProbe& probe, std::uint64_t* device_counts,
    std::uintptr_t stream) noexcept;
/// Write 50 device words at 25 relative positions on matching clean and semantic planes. An
/// optional reference may have different dimensions, with zero words written when absent. Sample
/// each plane independently using the floor of its extent times the percentage divided by 100.
[[nodiscard]] ExploreStorageStatus sample_explore_rendered_card(
    const ExploreRenderTargetView& clean, const ExploreRenderTargetView& semantic,
    const ExploreRenderTargetView& reference, std::uint64_t* device_samples,
    std::uintptr_t stream) noexcept;
}  // namespace mmltk::backend::imaging::explore
