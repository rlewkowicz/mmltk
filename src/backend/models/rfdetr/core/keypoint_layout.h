#pragma once
#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>
#include <torch/types.h>
#include "class_layout.h"
#include "keypoints/keypoint_prediction.h"
#include "reflected_tensor_packet.h"

namespace mmltk::backend::models::rfdetr {
/// Derives joint channel indices and packet width from the canonical prediction record.
using KeypointPredictionPacket = ReflectedTensorPacket<KeypointPrediction>;
static_assert(std::is_standard_layout_v<KeypointPrediction> &&
              sizeof(KeypointPrediction) == KeypointPredictionPacket::size * sizeof(float));

/// Owns immutable per-slot joint counts and offsets without retaining catalog objects or tensors.
/// Compact offsets count actual joints. Padded offsets include inactive entries, while trailing
/// classifier slots may have no schema.
class KeypointTensorLayout final {
public:
  /// Copies the physical slot counts and rejects schemas exceeding slot, foreground or per-class
  /// joint capacity.
  explicit KeypointTensorLayout(std::span<const std::uint16_t> counts = {});
  /// Reconstructs counts from a canonical boolean mask and rejects holes or redundant trailing
  /// padding.
  [[nodiscard]] static KeypointTensorLayout from_active_mask(const torch::Tensor& mask);

  /// Borrows the owned joint counts in physical classifier slot order.
  [[nodiscard]] std::span<const std::uint16_t> counts() const noexcept { return counts_; }

  /// Counts represented schema slots, excluding any omitted trailing classifier-only positions.
  [[nodiscard]] std::int64_t slot_count() const noexcept {
    return static_cast<std::int64_t>(counts_.size());
  }

  /// Returns the largest active joint count used as the uniform padded width.
  [[nodiscard]] std::int64_t maximum_joints() const noexcept { return maximum_joints_; }

  /// Counts only real joints across all represented classes.
  [[nodiscard]] std::int64_t compact_count() const noexcept { return compact_offsets_.back(); }

  /// Returns the combined width after every schema slot is padded to the largest class.
  [[nodiscard]] std::int64_t padded_count() const noexcept { return padded_count_; }

  /// Locates a slot’s first compact joint and accepts the one-past-last slot for the total extent.
  [[nodiscard]] std::int64_t compact_offset(std::size_t slot) const {
    return compact_offsets_.at(slot);
  }

  /// Locates a slot in fixed-width storage and rejects indices beyond the one-past-last extent.
  [[nodiscard]] std::int64_t padded_offset(std::size_t slot) const;
  /// Checks classifier width and, for named layouts, verifies every physical slot’s catalog joint
  /// count.
  void require_class_layout(const ResolvedClassLayout& layout) const;
  /// Builds a host boolean matrix with true entries for each class’s leading active joints.
  [[nodiscard]] torch::Tensor active_mask() const;
  /// Builds an attention exclusion mask that isolates different classes’ joints while allowing the
  /// shared leading token.
  [[nodiscard]] torch::Tensor class_mask() const;
  /// Expands compact prediction packets into per-class blocks with zero-filled inactive joints.
  [[nodiscard]] torch::Tensor pad(const torch::Tensor& compact) const;
  /// Sums active joint class contributions and adds zero columns for trailing classifier-only
  /// slots.
  [[nodiscard]] torch::Tensor class_logits(const torch::Tensor& padded, const torch::Tensor& active,
                                           std::int64_t classes) const;

private:
  /// Retains the number of active joints at each represented classifier index.
  std::vector<std::uint16_t> counts_;
  /// Stores cumulative real-joint counts including the terminal compact extent.
  std::vector<std::int64_t> compact_offsets_;
  /// Defines each class block’s joint capacity in padded tensors.
  std::int64_t maximum_joints_ = 0;
  /// Caches the total physical joint width including inactive rows.
  std::int64_t padded_count_ = 0;
};

/// Replaces nonfinite deltas with zero and maps coordinate offsets through reference box centers
/// and extents.
[[nodiscard]] torch::Tensor refine_keypoints(const torch::Tensor& delta,
                                             const torch::Tensor& references);
/// Matches compact source and destination rows by shared class and joint names in destination
/// order.
[[nodiscard]] std::vector<std::pair<std::int64_t, std::int64_t>> keypoint_transfer_rows(
    const ResolvedClassLayout& source, const KeypointTensorLayout& source_joints,
    const ResolvedClassLayout& destination, const KeypointTensorLayout& destination_joints);
}  // namespace mmltk::backend::models::rfdetr
