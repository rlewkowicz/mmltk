#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include "backend/ml/runtime/analysis_storage.h"
#include <stdexcept>
#include "backend/models/rfdetr/core/postprocess.h"
#include "common/system/numa_memory.h"
#include "backend/models/rfdetr/contract/prediction_limits.h"

namespace mmltk::backend::models::rfdetr {
/// Checked prediction storage bounds before class filtering and confidence thresholding.
struct PredictionCapacity final {
  /// Maximum ranked query and class pairs per image. The survivor count can be smaller.
  std::size_t candidates = 0U;
  /// Pixels in one output image, checked against the mask encoding limit.
  std::size_t pixels = 0U;
  /// Bytes for one dense eight-bit mask. Suppressed candidates require no retained mask.
  std::size_t mask_bytes = 0U;

  /// Resolve the lane's ranked output and widest active joint schema after class admission.
  [[nodiscard]] static ml::runtime::AnalysisOutputCapacity Analysis(
      std::size_t requested, std::int64_t queries, std::int64_t classes, std::uint32_t resolution,
      std::size_t eligible_classes, std::span<const std::uint16_t> joints) {
    const auto admitted =
        Resolve(requested, 1, queries, classes, resolution, resolution, false, eligible_classes);
    return {static_cast<std::uint32_t>(admitted.candidates),
            joints.empty() ? 0U : static_cast<std::uint32_t>(*std::ranges::max_element(joints))};
  }

  /// Check query, class, image, tensor and batch extents before allocating. Bound selection by
  /// physical pairs and return zero candidates when no foreground class is eligible.
  [[nodiscard]] static PredictionCapacity Resolve(
      std::size_t requested, std::size_t batch, std::int64_t queries, std::int64_t classes,
      std::uint32_t width, std::uint32_t height, bool masks,
      std::optional<std::size_t> eligible_classes = std::nullopt) {
    if (requested != 0 || !eligible_classes || *eligible_classes != 0)
      validate_prediction_candidates(requested);
    if (queries <= 0 || classes <= 0 || queries > std::numeric_limits<std::int32_t>::max() ||
        classes > std::numeric_limits<std::int32_t>::max())
      throw std::invalid_argument("RF-DETR backend candidate shape is invalid");
    const auto available = checked_prediction_extent(
        static_cast<std::size_t>(queries), static_cast<std::size_t>(classes),
        static_cast<std::size_t>(std::numeric_limits<std::int64_t>::max()));
    static_cast<void>(
        checked_prediction_extent(batch, available, kMaximumPredictionTensorBytes / sizeof(float)));
    const auto eligible = eligible_classes.value_or(static_cast<std::size_t>(classes));
    if (eligible > static_cast<std::size_t>(classes))
      throw std::invalid_argument("eligible class count exceeds physical logits width");
    const auto count = eligible == 0 ? 0U : std::min(requested, available);
    if (count)
      static_cast<void>(checked_prediction_extent(
          batch, count, kMaximumPredictionTensorBytes / (4U * sizeof(float))));
    const auto pixels = checked_prediction_extent(width, height, kMaximumEncodedMaskPixels);
    return {count, pixels,
            masks && count ? checked_prediction_extent(pixels, sizeof(std::uint8_t),
                                                       kMaximumPredictionTensorBytes)
                           : 0U};
  }
};

/// Bounds for materializing masks after filtering detections.
struct PredictionMaskChunk final {
  /// Maximum surviving detections to materialize together.
  std::size_t count = 0U;
  /// Allowed retained bytes including the final pinned host page's possible padding.
  std::size_t retained_limit = 0U;
  /// Per-plane storage required by this many masks at model and output dimensions.
  SelectedMaskCapacity capacity;

  /// Choose a chunk fitting the byte budget and each tensor limit. Permit one large mask
  /// when representable and charge the page-rounded host allocation.
  [[nodiscard]] static PredictionMaskChunk Resolve(std::size_t survivors, std::size_t model_height,
                                                   std::size_t model_width, std::size_t height,
                                                   std::size_t width, std::size_t dtype_bytes) {
    validate_prediction_candidates(survivors);
    const auto one =
        SelectedMaskCapacity::Resolve(1U, model_height, model_width, height, width, dtype_bytes);
    const auto limit = std::max(kPredictionMaskChunkBytes, one.Total());
    auto count = std::min(survivors, limit / one.Total());
    for (const auto bytes : one.bytes)
      count = std::min(count, kMaximumPredictionTensorBytes / bytes);
    auto capacity =
        SelectedMaskCapacity::Resolve(count, model_height, model_width, height, width, dtype_bytes);
    capacity.bytes.back() = mmltk::common::system::page_rounded_bytes(capacity.bytes.back());
    // The registered host allocation owns whole pages. Its maximum padding
    // is charged separately from the chunk's useful pixel storage.
    const auto padding = mmltk::common::system::host_page_size() - 1U;
    if (limit > std::numeric_limits<std::size_t>::max() - padding)
      throw std::invalid_argument("RF-DETR mask retained capacity overflows");
    return {count, limit + padding, capacity};
  }
};

/// Physical transfer plan selected independently of the admitted survivor count.
struct PredictionMaskReadback final {
  /// True when encoding can read packed bits at lower total storage cost.
  bool packed = false;
  /// Stride of a single mask, in bytes, with the last packed byte rounded up.
  std::size_t bytes_per_mask = 0U;
  /// Plane sizes including the actual page-rounded host readback buffer.
  SelectedMaskCapacity capacity;
  /// Scratch bytes for packing device output, zero for dense transfers.
  std::size_t device_bytes = 0U;

  /// Use packing for encoded output only when device plus pinned storage costs less
  /// than dense host storage and retained high-water allocations still fit.
  [[nodiscard]] static PredictionMaskReadback Resolve(const PredictionMaskChunk& chunk,
                                                      std::size_t pixels, bool encoded,
                                                      const SelectedMaskCapacity& retained,
                                                      std::size_t retained_packed_bytes) {
    PredictionMaskReadback result{false, pixels, chunk.capacity, 0U};
    if (!encoded)
      return result;
    const auto stride = pixels / 8U + (pixels % 8U != 0U ? 1U : 0U);
    const auto packed_bytes =
        checked_prediction_extent(chunk.count, stride, kMaximumPredictionTensorBytes);
    const auto host_bytes = mmltk::common::system::page_rounded_bytes(packed_bytes);
    if (packed_bytes + host_bytes < chunk.capacity.bytes.back()) {
      result.packed = true;
      result.bytes_per_mask = stride;
      result.capacity.bytes.back() = host_bytes;
      result.device_bytes = packed_bytes;
      if (!result.FitsRetained(retained, retained_packed_bytes, chunk.retained_limit))
        return {false, pixels, chunk.capacity, 0U};
    }
    return result;
  }

  /// Charge the larger of retained and requested storage for each plane and for device
  /// packing before admitting reuse under the supplied ceiling.
  [[nodiscard]] bool FitsRetained(SelectedMaskCapacity retained, std::size_t packed_device_bytes,
                                  std::size_t limit) const {
    for (std::size_t plane = 0U; plane < retained.bytes.size(); ++plane)
      retained.bytes[plane] = std::max(retained.bytes[plane], capacity.bytes[plane]);
    const auto total = retained.Total();
    return total <= limit && std::max(packed_device_bytes, device_bytes) <= limit - total;
  }
};
}  // namespace mmltk::backend::models::rfdetr
