#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>
#include "gpu_augment_types.h"
#include "backend/data/compiled/compiled_format.h"

namespace mmltk::backend::models::rfdetr {
struct GpuAugmentationConfig;

/// Identifies a copy-paste candidate by its original sample, instance and geometry.
struct GpuAugmentationDonor {
  /// Compiled category, with a negative value marking an unusable slot.
  std::int64_t label = -1;
  /// Compiled sample index used to exclude self-pastes.
  std::uint32_t dataset_index = 0U;
  /// Area in source pixel units supplied by the candidate builder.
  float area = 0.0F;
  /// Normalized left, top, right and bottom edges before image augmentation.
  std::array<float, 4> box{};
  /// Selects original mask support in place of a rectangular paste.
  bool has_mask = false;
  /// Packed source sample and instance indices for recovering the original annotation.
  std::uint64_t sampling_identity = 0;
  /// Compares category, source identity, support mode and exact geometry.
  constexpr bool operator==(const GpuAugmentationDonor&) const noexcept = default;

  /// Packs the sample into the high 32 bits and the instance ordinal into the low 32 bits.
  [[nodiscard]] static constexpr std::uint64_t identity(std::uint32_t dataset,
                                                        std::uint32_t ordinal) noexcept {
    return (static_cast<std::uint64_t>(dataset) << 32) | ordinal;
  }

  /// Recovers the sample index and original instance ordinal in that order.
  [[nodiscard]] static constexpr std::pair<std::uint32_t, std::uint32_t> indices(
      std::uint64_t sampling) noexcept {
    return {static_cast<std::uint32_t>(sampling >> 32), static_cast<std::uint32_t>(sampling)};
  }

  /// Combines a packed instance's class and mask flag with supplied source coordinates, area and
  /// identity.
  [[nodiscard]] static GpuAugmentationDonor from_instance(
      const data::PackedInstance& instance, std::uint32_t dataset, std::uint32_t ordinal,
      float source_area, const std::array<float, 4>& source_box) noexcept {
    return {instance.class_id,         dataset, source_area, source_box, instance.has_mask(),
            identity(dataset, ordinal)};
  }
};

/// Records the spatial decisions shared by pixel processing, target generation and donor selection
/// for one image.
struct AugmentationImagePlan {
  /// Final dropout and rectangle exclusions in output coordinates.
  AugmentationSpatialErasure erasure;
  /// Maps normalized original points to the augmented image.
  std::array<float, kAugmentationTransformSize> forward = kIdentityAugmentationTransform;
  /// Maps normalized output samples back to the original image.
  std::array<float, kAugmentationTransformSize> inverse = kIdentityAugmentationTransform;
  /// Requests the class-specific left-right joint permutation for source points.
  bool horizontal_flip = false;
  /// Absolute affine determinant before clipping to the image.
  float area_scale = 1.0F;
  /// Uniform resize factor applied after flips and rotation.
  float resize_scale = 1.0F;
  /// Horizontal placement in normalized output units, negative for a left crop.
  float resize_offset_x = 0.0F;
  /// Vertical placement in normalized output units, negative for a top crop.
  float resize_offset_y = 0.0F;
  /// Deterministic draw used to select an original instance for later pastes.
  float cache_choice = 0.0F;
  /// Original instance position selected for the donor cache, or minus one if absent.
  std::int64_t cache_source_ordinal = -1;
  /// Metadata of the source candidate to retain for a later image.
  GpuAugmentationDonor cache_source{};
  /// Original host donor runs borrowed from the adapter through target preparation.
  const mmltk::backend::data::RLEPair* paste_support = nullptr;
  /// Number of donor runs available at the borrowed support pointer.
  std::size_t paste_support_count = 0;
  /// Original host keypoints borrowed for projection with the donor transform.
  const mmltk::backend::data::PackedKeypoint* paste_joints = nullptr;
  /// Number of packed points available for the pasted instance.
  std::size_t paste_joint_count = 0;
  /// Limits donor coverage to mask samples instead of its box.
  bool paste_masked = false;
  /// Selected donor storage slot, negative when no paste is applied.
  std::int64_t paste_donor_slot = -1;
  /// Category to assign the pasted target, negative without a donor.
  std::int64_t paste_label = -1;
  /// Packed sample and ordinal used to find the admitted donor's annotations.
  std::uint64_t paste_sampling_identity = 0;
  /// Original area carried from the donor in pixel units.
  float paste_source_area = 0.0F;
  /// Normalized donor edges before placement in the receiving image.
  std::array<float, 4> paste_source_box{};
  /// Clipped normalized donor rectangle before visible support is measured.
  std::array<float, 4> paste_output_box{};
  /// Maps normalized output coordinates into the original donor image.
  std::array<float, kAugmentationTransformSize> paste_inverse = kIdentityAugmentationTransform;
  /// Compares plan values and borrowed pointer identities without reading their pointees.
  constexpr bool operator==(const AugmentationImagePlan&) const noexcept = default;
};

/// Tests the master switch and keyed probability draw independently of donor availability.
[[nodiscard]] bool augmentation_paste_admitted(const GpuAugmentationConfig& config,
                                               std::uint64_t key) noexcept;
/// Draws geometry, erasure and eligible donor placement identically for logical history and device
/// launch preparation.
[[nodiscard]] AugmentationImagePlan plan_augmentation_image(const GpuAugmentationConfig&,
                                                            std::uint64_t key,
                                                            std::uint32_t dataset_index,
                                                            const GpuAugmentationDonor* selected,
                                                            std::int64_t donor_slot);

/// Retains reusable per-image decisions and batch-wide effect flags.
struct AugmentationBatchPlan {
  /// Storage for image plans in original batch order.
  std::vector<AugmentationImagePlan> images;
  /// Number of valid entries in the current prefix of image storage.
  std::size_t active_size = 0;
  /// Signals that image geometry may require target coordinates to be remapped.
  bool transforms_geometry = false;
  /// Indicates that at least one active image drew pixel dropout or rectangular erasure.
  bool erases_spatial_support = false;
  /// Indicates whether donor selection participates in this batch.
  bool copy_paste_enabled = false;
};
}  // namespace mmltk::backend::models::rfdetr
