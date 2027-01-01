#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cuda_runtime_api.h>
#include "backend/data/compiled/compiled_format.h"
#include "backend/data/loading/compiled_slice.h"
#include "backend/data/mask_run.h"
#include "backend/models/rfdetr/augmentation/compiled_annotation.h"
#include "backend/models/rfdetr/augmentation/gpu_augment_types.h"

/// Share fixed device descriptors and host submission checks for gallery rendering.
namespace mmltk::backend::imaging::explore::detail {
/// Host-only freshness check for new launches. Already queued work retains its normal lifetime.
struct ExploreRenderDemand final {
  /// Borrow the current generation counter during submission or leave null to disable checks.
  const std::atomic<std::uint64_t>* latest_generation = nullptr;
  /// Generation requested by the owner of this submission.
  std::uint64_t generation = 0U;

  /// Permit unguarded launches or require an exact generation match.
  [[nodiscard]] bool valid() const noexcept {
    return latest_generation == nullptr ||
           latest_generation->load(std::memory_order_acquire) == generation;
  }
};

// CLEANUP-IGNORE: The lock-free demand assertion precedes an independent fixed kernel input ABI.
static_assert(std::atomic<std::uint64_t>::is_always_lock_free);

/// Describe one contained thumbnail and its full-canvas annotation slice.
struct ExploreRenderCardDescriptorAbi final {
  // CLEANUP-IGNORE: Card erasure and source fields form a fixed input ABI unrelated to the diagnostic envelope.
  /// Augmentation regions suppressing mask samples on this card.
  mmltk::backend::models::rfdetr::AugmentationSpatialErasure erasure{};
  // CLEANUP-IGNORE: The card pixel pointer and following dimensions are a fixed CUDA input layout, not trace storage.
  /// Borrow planar device samples when a compiled slice is unavailable.
  const float* pixels = nullptr;
  /// Compiled backing used in preference to the raw pixel pointer.
  data::CompiledSlice slice{};
  // CLEANUP-IGNORE: This fixed card-input kernel ABI preserves its independently versioned source geometry.
  /// Number of columns in the full compiled canvas.
  std::uint32_t source_width = 0U;
  /// Number of rows in the full compiled canvas.
  std::uint32_t source_height = 0U;
  // Stored content in the compiled allocation; annotations remain full-canvas.
  /// Left column of stored content within the allocation.
  std::uint32_t crop_x = 0U;
  /// Top row of stored content within the allocation.
  std::uint32_t crop_y = 0U;
  /// Stored content width in source pixels.
  std::uint32_t crop_width = 0U;
  /// Stored content height in source pixels.
  std::uint32_t crop_height = 0U;
  /// Horizontal inset in card-local destination pixels.
  std::uint32_t image_x = 0U;
  /// Vertical inset in card-local destination pixels.
  std::uint32_t image_y = 0U;
  /// Width of the contained thumbnail in pixels.
  std::uint32_t image_width = 0U;
  /// Height of the contained thumbnail in pixels.
  std::uint32_t image_height = 0U;
  /// First instance descriptor assigned to this card.
  std::uint32_t annotation_offset = 0U;
  /// Number of consecutive instances belonging to this card.
  std::uint32_t annotation_count = 0U;
  /// Source dataset slot represented by the thumbnail.
  std::uint32_t compiled_index = 0U;
  /// Compiled source slot supplying a pasted instance.
  std::uint32_t donor_index{};
  /// Instance position within the donor image.
  std::uint32_t donor_ordinal{};
  /// Indicate that augmentation changed the source geometry.
  bool transformed{};
  /// Include a donor object in the projected scene.
  bool has_paste{};
  /// Use donor mask support to restrict pasted coverage.
  bool paste_masked{};
  /// Apply horizontal reflection when projecting landmarks.
  bool flip{};
  /// Six affine coefficients mapping original geometry to augmented coordinates.
  float forward[models::rfdetr::kAugmentationTransformSize]{1, 0, 0, 0, 1, 0};
  /// Affine mapping from pasted coordinates back into donor space.
  float paste_inverse[models::rfdetr::kAugmentationTransformSize]{1, 0, 0, 0, 1, 0};
  /// Carry selection state independently of image availability.
  std::uint8_t selected = 0U;
  /// Request deterministic padding without sampling image data.
  std::uint8_t placeholder = 0U;
  /// Two padding bytes reserved for the card layout.
  std::uint8_t reserved[2U]{};
};

/// Project an instance with normalized geometry and references to shared mask and pose arrays.
struct ExploreRenderAnnotationDescriptorAbi final {
  /// Normalized left, top, right and bottom edges on the full canvas.
  float box_xyxy[4U]{};
  /// Coarse normalized rejection bounds before exact inverse mask sampling.
  float mask_bounds[4U]{};
  /// Use encoded support when resolving coverage and occlusion.
  bool mask_present = false;
  /// Map normalized sample positions back into source mask coordinates.
  float inverse[models::rfdetr::kAugmentationTransformSize]{1.0F, 0.0F, 0.0F, 0.0F, 1.0F, 0.0F};
  /// First pair in the shared foreground interval array.
  std::uint32_t rle_offset = 0U;
  /// Number of consecutive pairs available to this mask.
  std::uint32_t rle_count = 0U;
  /// First packed keypoint for this instance.
  std::uint32_t joint_offset = 0U;
  /// Number of keypoints in the instance span.
  std::uint32_t joint_count = 0U;
  /// Owning card’s position in the compact batch.
  std::uint32_t card_index = 0U;
  /// Class index used for visibility, tint and skeleton topology.
  std::uint16_t class_id = 0U;
  /// Covering annotation index or a negative value for no occlusion.
  std::int32_t occluder_index = -1;
  /// Source or donor annotation ordinal used to prepare the projection request.
  std::uint32_t source_ordinal{};
  /// Select donor geometry when preparing the projection request.
  bool donor{};
};

/// Projected keypoint with packed visibility information.
struct ExploreRenderJointAbi final {
  /// Horizontal normalized coordinate in the model canvas.
  float x = 0;
  /// Vertical normalized coordinate in the model canvas.
  float y = 0;
  /// Zero skips drawing and two selects a solid marker.
  std::uint8_t visibility = 0;
  /// Three padding bytes matching the packed keypoint layout.
  std::uint8_t reserved[3]{};
};

/// Pair of local joint positions in a class skeleton.
struct ExploreRenderEdgeAbi final {
  /// First endpoint relative to the instance joint span.
  std::uint16_t first = 0;
  /// Second endpoint relative to the instance joint span.
  std::uint16_t second = 0;
};

/// Borrow device output ranges for one compiled instance projection.
struct CompiledAnnotationOutput final {
  /// Destination descriptor written when projected support exists.
  ExploreRenderAnnotationDescriptorAbi* annotation{};
  /// Shared output for copying foreground intervals.
  data::RLEPair* runs{};
  /// Shared output for transformed and visibility-coded landmarks.
  data::PackedKeypoint* joints{};
  /// Compact card index assigned to the projected instance.
  std::uint32_t card{};
  /// Pair index where the copied mask starts.
  std::uint32_t run_offset{};
  /// Requested number of source pairs to copy.
  std::uint32_t run_count{};
  /// First output landmark slot, with space for the projection capacity.
  std::uint32_t joint_offset{};
};

/// Queue projection into caller-owned buffers. Reject invalid projection inputs and missing
/// required outputs.
[[nodiscard]] cudaError_t project_compiled_annotation_cuda(const models::rfdetr::TargetProjection&,
                                                           CompiledAnnotationOutput, cudaStream_t);
/// Copy the requested class edges onto the stream, rejecting invalid ranges or absent nonempty
/// destinations.
[[nodiscard]] cudaError_t project_compiled_edges_cuda(const data::SemanticSlice&, unsigned category,
                                                      unsigned count, ExploreRenderEdgeAbi*,
                                                      cudaStream_t);

/// Share appearance and skeleton connectivity among instances of a class.
struct ExploreRenderClassDescriptorAbi final {
  /// First edge in the packed topology buffer.
  std::uint32_t edge_offset = 0;
  /// Number of endpoint pairs for this class.
  std::uint32_t edge_count = 0;
  /// Three RGB bytes used for outlines and mask tint.
  std::uint8_t color[3U]{255U, 0U, 0U};
  /// Inline class caption storage. The gallery copies up to 31 bytes and leaves the final byte
  /// zero.
  char name[32U]{};
  /// Number of meaningful bytes in the caption.
  std::uint8_t length = 0U;
  /// Permit drawing this class when nonzero.
  std::uint8_t visible = 1U;
  /// Two trailing bytes retained for class descriptor alignment.
  std::uint8_t reserved[2U]{};
  // CLEANUP-IGNORE: This explicit Explore CUDA ABI record preserves its kernel-specific field order and types.
};

/// Identify the viewport request and individual patch revision.
struct ExploreRenderTileGenerationAbi final {
  /// Viewport generation required by the submitted batch.
  std::uint64_t viewport = 0U;
  /// Revision assigned to this patch by the owning lane.
  std::uint64_t tile = 0U;
  /// Require matching viewport and patch revisions.
  [[nodiscard]] bool operator==(const ExploreRenderTileGenerationAbi&) const noexcept = default;
};

/// Independent destination patch tied to a compact card and request generation.
struct ExploreRenderTileDescriptorAbi final {
  /// Compact descriptor index ignored for placeholder tiles.
  std::uint32_t card_index = 0U;
  /// First destination column in atlas pixels.
  std::uint32_t destination_x = 0U;
  /// First destination row on the base plane.
  std::uint32_t destination_y = 0U;
  /// Signed row adjustment applied only to semantic output.
  std::int32_t semantic_y_offset = 0;
  /// Number of columns patched within the target.
  std::uint32_t destination_width = 0U;
  /// Number of rows patched within the target.
  std::uint32_t destination_height = 0U;
  /// Request identity retained until the lane completes.
  ExploreRenderTileGenerationAbi generation{};
  /// Fill this region without reading its card when set.
  std::uint8_t placeholder = 0U;
  /// Seven trailing bytes reserved in the patch descriptor.
  std::uint8_t reserved[7U]{};
  /// Compare geometry, card, generation and all flag and padding bytes.
  [[nodiscard]] bool operator==(const ExploreRenderTileDescriptorAbi&) const noexcept = default;
};

/// Borrow an RGBA device surface with an explicit row stride.
struct ExploreRenderTargetViewAbi final {
  /// Writable device address of the first pixel.
  std::uint8_t* data = nullptr;
  /// Byte distance between adjacent row starts.
  std::size_t pitch_bytes = 0U;
  /// Active pixels across each destination row.
  std::uint32_t width = 0U;
  /// Number of destination rows available.
  std::uint32_t height = 0U;

  /// Require a non-null buffer, positive dimensions and at least four bytes per pixel per row.
  [[nodiscard]] bool valid() const noexcept {
    return data != nullptr && width != 0U && height != 0U &&
           pitch_bytes >= static_cast<std::size_t>(width) * 4U;
  }
};

/// Define physical-copy and semantic regions for rendered thumbnail diagnostics.
struct ExploreRenderedCardProbeAbi final {
  // The receiver-owned clean thumbnail is the physical-copy reference.
  // Diagnostic collection never retains a raw compiled-image lane.
  // CLEANUP-IGNORE: The receiver-owned reference begins a fixed probe ABI, not a host diagnostic record.
  /// Borrow the receiver’s retained clean thumbnail without holding the compiled image lane.
  ExploreRenderTargetViewAbi reference{};
  // CLEANUP-IGNORE: Probe content geometry is not interchangeable with source or crop geometry.
  /// First column inside the contained image.
  std::uint32_t content_x = 0U;
  /// First row inside the contained image.
  std::uint32_t content_y = 0U;
  /// Positive content width within the clean surface.
  std::uint32_t content_width = 0U;
  /// Positive content height within the clean surface.
  std::uint32_t content_height = 0U;
  // CLEANUP-IGNORE: Probe box geometry is a separate semantic region within the fixed output ABI.
  /// First semantic column of the probe rectangle.
  std::uint32_t box_x = 0U;
  /// First semantic row of the probe rectangle.
  std::uint32_t box_y = 0U;
  /// Semantic rectangle width exceeding two pixels to leave an interior.
  std::uint32_t box_width = 0U;
  /// Semantic rectangle height exceeding two pixels to leave an interior.
  std::uint32_t box_height = 0U;
};

/// Bound row-major diagnostic sampling to common relative positions across surfaces. Pack clean and
/// semantic RGBA into the low and high halves of the first 64-bit word and retained clean RGBA into
/// the low half of the second.
struct ExploreRenderedCardSampleGridAbi final {
  /// Number of fractional positions sampled per axis.
  static constexpr std::size_t kAxisCount = 5U;
  /// Total grid points in one diagnostic readback.
  static constexpr std::size_t kSampleCount = kAxisCount * kAxisCount;
  /// Two 64-bit words per point pack clean and semantic RGBA followed by retained clean RGBA.
  static constexpr std::size_t kWordsPerSample = 2U;
  /// Percentage coordinates independently rounded down against each target extent.
  std::uint32_t percent[kAxisCount]{5U, 35U, 50U, 65U, 95U};
};

/// Element limits for the device arrays borrowed by one submission.
struct ExploreRenderScratchCapacitiesAbi final {
  /// Available thumbnail descriptor slots.
  std::uint32_t cards = 0U;
  /// Available projected instance slots.
  std::uint32_t annotations = 0U;
  /// Available start and length pairs across all masks.
  std::uint32_t rle_pairs = 0U;
  /// Available packed landmark positions.
  std::uint32_t joints = 0U;
  /// Available skeleton connections across all classes.
  std::uint32_t edges = 0U;
  /// Available class appearance records.
  std::uint32_t classes = 0U;
  /// Available independent destination patches.
  std::uint32_t tiles = 0U;
};

/// Read-only device inputs retained by the caller through stream completion.
struct ExploreRenderScratchViewAbi final {
  /// Compact source and placement records indexed by tiles.
  const ExploreRenderCardDescriptorAbi* cards = nullptr;
  /// Projected geometry addressed by card spans.
  const ExploreRenderAnnotationDescriptorAbi* annotations = nullptr;
  /// Packed foreground intervals matching the compiled pair layout.
  const void* rle_pairs = nullptr;
  /// Packed keypoints matching the device joint layout.
  const void* joints = nullptr;
  /// Class skeleton endpoints relative to each instance’s joints.
  const ExploreRenderEdgeAbi* edges = nullptr;
  /// Indexed visibility, palette and topology metadata.
  const ExploreRenderClassDescriptorAbi* classes = nullptr;
  /// Request-owned patches for the current viewport.
  const ExploreRenderTileDescriptorAbi* tiles = nullptr;
  /// Element counts bounding access to each borrowed array.
  ExploreRenderScratchCapacitiesAbi capacities{};
};

/// Dispatch dimensions and generation shared by a set of atlas patches.
struct ExploreRenderTileBatchViewAbi final {
  // CLEANUP-IGNORE: Tile-batch capacities are fixed kernel ABI fields, not host payload-layout bookkeeping.
  /// Number of patch descriptors submitted together.
  std::uint32_t tile_count = 0U;
  /// Owner’s upper bound on descriptors in the batch.
  std::uint32_t tile_capacity = 0U;
  /// Largest destination width in pixels for launch sizing.
  std::uint32_t max_tile_width = 0U;
  /// Largest destination height in pixels for launch sizing.
  std::uint32_t max_tile_height = 0U;
  /// Nonzero viewport identity used to discard obsolete patches.
  std::uint64_t viewport_generation = 0U;
};

/// Overlay controls independent of base-image submission.
struct ExploreRenderSemanticViewAbi final {
  /// Number of projected instances available to the render.
  std::uint32_t annotation_count = 0U;
  /// Total foreground interval pairs available for sampling.
  std::uint32_t rle_count = 0U;
  /// Number of indexed class records in use.
  std::uint32_t class_count = 0U;
  /// Enable exterior object outlines.
  std::uint8_t show_boxes = 1U;
  /// Enable foreground tinting on supported pixels.
  std::uint8_t show_masks = 1U;
  /// Enable joint markers and skeletal connections.
  std::uint8_t show_keypoints = 1U;
  /// One byte reserved for the semantic control layout.
  std::uint8_t reserved[1U]{};
};

/// Shared dimensions and plane choice for compact thumbnail submissions.
struct ExploreRenderAtlasViewAbi final {
  /// Square thumbnail side in destination pixels.
  std::uint32_t card_extent = 0U;
  /// Number of addressable cards in this batch.
  std::uint32_t card_count = 0U;
  /// Positive source canvas width in pixels.
  std::uint32_t source_width = 0U;
  /// Positive source canvas height in pixels.
  std::uint32_t source_height = 0U;
  /// Sample image pixels when set, otherwise initialize a transparent overlay.
  std::uint8_t draw_base = 1U;
  /// Three trailing bytes reserved for atlas parameters.
  std::uint8_t reserved[3U]{};
};

/// Render a selected source crop across a dedicated output surface.
struct ExploreRenderDetailViewAbi final {
  /// Exclude spatially erased regions from the mask overlay.
  mmltk::backend::models::rfdetr::AugmentationSpatialErasure erasure{};
  /// Borrow source device planes when rendering without compiled backing.
  const float* pixels = nullptr;
  /// Alternative compiled pixel storage selected when its bytes are present.
  data::CompiledSlice slice{};
  // CLEANUP-IGNORE: The CUDA render ABI and the borrowed neural-upscale request are distinct formats with independent storage and lifetime contracts.
  /// Width of the full model image in pixels.
  std::uint32_t source_width = 0U;
  /// Height of the full model image in pixels.
  std::uint32_t source_height = 0U;
  /// First source column shown in the detail target.
  std::uint32_t crop_x = 0U;
  /// First source row shown in the detail target.
  std::uint32_t crop_y = 0U;
  /// Positive number of displayed source columns.
  std::uint32_t crop_width = 0U;
  /// Positive number of displayed source rows.
  std::uint32_t crop_height = 0U;
  /// Choose image sampling or a separate transparent annotation plane.
  std::uint8_t draw_base = 1U;
  /// Three trailing bytes reserved for detail parameters.
  std::uint8_t reserved[3U]{};
};

/// Packed foreground interval compatible with compiled mask storage.
struct __attribute__((packed)) ExploreRenderRlePairAbi final {
  /// First covered pixel in flattened row order.
  std::uint32_t start = 0U;
  /// Consecutive foreground pixels covered from the start.
  std::uint32_t length = 0U;
};
}  // namespace mmltk::backend::imaging::explore::detail
