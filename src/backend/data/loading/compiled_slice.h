#pragma once
#include "common/types/cuda_qualifiers.h"
#include <cstddef>
#include <cstdint>
#include <algorithm>
#include <optional>
#ifdef __CUDACC__
#include <cuda_runtime.h>
#endif
#include "frameworks/gpu/memory/dma_backing.h"
#include "backend/data/compiled/compiled_format.h"
#include "backend/data/compiled/compiled_format_limits.h"
#include "backend/data/mask_run.h"

namespace mmltk::backend::data {
/// Partition a checked source extent into fixed DMA slots and an optional short tail. Only disk
/// extents include on-disk padding.
struct SliceExtent final {
  /// Describe one fragment's displacement, data length and physical storage.
  struct Part {
    /// Locate this fragment relative to the complete extent in bytes.
    std::uint32_t relative;
    /// Count logical data bytes in this fragment before padding.
    std::uint32_t useful;
    /// Count all stored fragment bytes including any alignment tail.
    std::uint32_t padded;
  };

  /// Measure the addressable payload length in bytes.
  std::uint32_t useful;
  /// Measure the full physical source length in bytes.
  std::uint32_t padded;

  /// Reject empty data, insufficient storage or a padded size above the DMA source limit.
  [[nodiscard]] static constexpr std::optional<SliceExtent> checked(
      std::uint64_t bytes, std::uint64_t storage) noexcept {
    if (!bytes || bytes > storage || storage > frameworks::gpu::kDmaSourceBytes)
      return {};
    return SliceExtent{static_cast<std::uint32_t>(bytes), static_cast<std::uint32_t>(storage)};
  }

  /// Return the number of slots required by the padded extent.
  [[nodiscard]] constexpr unsigned count() const noexcept {
    return 1U + (padded - 1U) / frameworks::gpu::kDmaSlotBytes;
  }

  /// Describe the useful and physical ranges for a valid zero-based slot index.
  [[nodiscard]] constexpr Part part(unsigned index) const noexcept {
    constexpr auto slot = frameworks::gpu::kDmaSlotBytes;
    const auto offset = index * slot;
    return {offset, offset < useful ? std::min(slot, useful - offset) : 0U,
            std::min(slot, padded - offset)};
  }
};

/// Pass borrowed fragments to a kernel with full slots before the tail and image planes bounded by
/// the issuer.
struct CompiledSlice final {
  /// Retain device addresses in logical slot order for the duration of GPU use.
  frameworks::gpu::SourceFragments fragments{};
  /// Limit reads to the useful byte prefix.
  std::uint32_t bytes{};
  /// Step between stored image rows in bytes.
  std::uint32_t row_stride{};
  /// Step between color planes in bytes.
  std::uint32_t plane_stride{};
  /// Identify the logical source sample behind these addresses.
  std::uint64_t sample{};
  /// Bind the fragment set to a nonzero source generation.
  std::uint64_t generation{};

  /// Expose a float pointer only for a nonempty single-slot payload.
  [[nodiscard]] const float* contiguous() const noexcept {
    return bytes && bytes <= frameworks::gpu::kDmaSlotBytes
               ? reinterpret_cast<const float*>(fragments[0])
               : nullptr;
  }

  /// Check an arbitrary byte interval against the useful extent without overflowing.
  MMLTK_HOST_DEVICE constexpr bool covers(std::uint64_t offset,
                                          std::uint64_t length) const noexcept {
    return bytes <= frameworks::gpu::kDmaSourceBytes && offset <= bytes && length <= bytes - offset;
  }

  /// Require a valid extent, a nonzero generation and every referenced fragment address.
  [[nodiscard]] bool complete() const noexcept {
    const auto extent = SliceExtent::checked(bytes, bytes);
    if (!generation || !extent)
      return false;
    for (unsigned i = 0; i < extent->count(); ++i)
      if (!fragments[i])
        return false;
    return true;
  }
#ifdef __CUDACC__
  /// Locate a device byte at an already validated payload offset.
  __device__ __forceinline__ const std::uint8_t* at(unsigned offset) const {
    return fragments.at(offset);
  }

  /// Load a float pixel by a valid element index across slot boundaries.
  __device__ __forceinline__ float pixel(unsigned element) const {
    return *reinterpret_cast<const float*>(at(element * sizeof(float)));
  }

  /// Load a typed value across fragments or return its default for an invalid range or missing
  /// endpoint.
  template <typename T>
  __device__ __forceinline__ T value(std::uint64_t position) const {
    static_assert(sizeof(T) <= frameworks::gpu::kDmaSlotBytes);
    if (!covers(position, sizeof(T)))
      return {};
    const auto offset = static_cast<unsigned>(position);
    if (!fragments[offset / frameworks::gpu::kDmaSlotBytes] ||
        !fragments[(offset + sizeof(T) - 1) / frameworks::gpu::kDmaSlotBytes])
      return {};
    T result{};
    auto* out = reinterpret_cast<std::uint8_t*>(&result);
#pragma unroll
    for (unsigned i = 0; i < sizeof(T); ++i)
      out[i] = *at(offset + i);
    return result;
  }
#endif
};

/// Describe numeric annotation columns within a borrowed device slice. Use offsets from the
/// admitted layout independently of CUDA structure padding.
struct NumericSlice final {
  /// Retain the sampled numeric bytes and their source binding.
  CompiledSlice data{};
  /// Locate the packed instance array in bytes.
  unsigned labels{};
  /// Locate the mask run array in bytes.
  unsigned runs{};
  /// Locate the per-instance joint ranges in bytes.
  unsigned spans{};
  /// Locate packed joint data relative to the payload start in bytes.
  unsigned joints{};
  /// Count accessible annotation records.
  unsigned instances{};
  /// Bound all mask run references in this sample.
  unsigned run_count{};
  /// Bound keypoint access and indicate whether joint spans are present.
  unsigned joint_count{};

  /// Check the complete backing and every required annotation column extent.
  [[nodiscard]] bool valid() const noexcept {
    return data.complete() && data.covers(labels, instances * sizeof(PackedInstance)) &&
           data.covers(runs, run_count * sizeof(RLEPair)) &&
           (!joint_count || (data.covers(spans, instances * sizeof(PackedJointSpan)) &&
                             data.covers(joints, joint_count * sizeof(PackedKeypoint))));
  }
#ifdef __CUDACC__
  /// Read a packed label by ordinal or return a default record for an invalid index.
  __device__ PackedInstance instance(unsigned ordinal) const {
    return ordinal < instances
               ? data.value<PackedInstance>(labels + ordinal * sizeof(PackedInstance))
               : PackedInstance{};
  }

  /// Resolve an instance-relative run only for an aligned and completely bounded mask range.
  __device__ RLEPair run(const PackedInstance& label, unsigned index) const {
    const auto first = label.mask_rle_offset / sizeof(RLEPair);
    if (index >= label.mask_rle_pairs || label.mask_rle_offset % sizeof(RLEPair) ||
        first > run_count || label.mask_rle_pairs > run_count - first)
      return {};
    return data.value<RLEPair>(runs + (first + index) * sizeof(RLEPair));
  }

  /// Return a joint range only if its reserved field, capacity and storage limits are valid.
  __device__ PackedJointSpan joint_span(unsigned ordinal, unsigned capacity) const {
    if (!joint_count || ordinal >= instances)
      return {};
    const auto span = data.value<PackedJointSpan>(spans + ordinal * sizeof(PackedJointSpan));
    if (span.reserved || span.count > capacity || span.offset > joint_count ||
        span.count > joint_count - span.offset ||
        !data.covers(joints + span.offset * sizeof(PackedKeypoint),
                     span.count * sizeof(PackedKeypoint)))
      return {};
    return span;
  }

  /// Read a point from a checked joint range or return a default value when out of bounds.
  __device__ PackedKeypoint point(const PackedJointSpan& span, unsigned index) const {
    if (index >= span.count || span.offset > joint_count || span.count > joint_count - span.offset)
      return {};
    return data.value<PackedKeypoint>(joints + (span.offset + index) * sizeof(PackedKeypoint));
  }

  /// Binary-search an instance's sorted runs for the flattened pixel.
  __device__ bool contains(const PackedInstance& label, unsigned pixel) const {
    unsigned first = 0, end = label.mask_rle_pairs;
    while (first < end) {
      const auto middle = (first + end) / 2;
      const auto item = run(label, middle);
      if (pixel < item.start)
        end = middle;
      else if (pixel - item.start < item.length)
        return true;
      else
        first = middle + 1;
    }
    return false;
  }

  /// Use one block per output row and fill independent 64-bit words, combining runs that share a
  /// word.
  __device__ void pack_mask(const PackedInstance& label, std::int64_t* output,
                            unsigned words) const {
    // One block owns this output row. Fill independent words even when
    // several adjacent runs share the same word.
    for (unsigned i = threadIdx.x; i < words; i += blockDim.x) {
      std::uint64_t packed{};
      unsigned first = 0, end = label.mask_rle_pairs;
      while (first < end) {
        const unsigned middle = (first + end) / 2;
        const auto item = run(label, middle);
        if (static_cast<std::uint64_t>(item.start) + item.length <= std::uint64_t{i} * 64U)
          first = middle + 1;
        else
          end = middle;
      }
      for (unsigned j = first; j < label.mask_rle_pairs; ++j) {
        const auto item = run(label, j);
        if (item.start >= (i + 1) * 64U)
          break;
        const auto low = item.start > i * 64U ? item.start - i * 64U : 0U;
        const auto high = min(item.start + item.length - i * 64U, 64U);
        if (high > low)
          packed |= (~std::uint64_t{} >> (64U - high)) & (~std::uint64_t{} << low);
      }
      output[i] = static_cast<std::int64_t>(packed);
    }
  }
#endif
};

/// Read class-specific keypoint transformations from device-resident catalog data.
struct SemanticSlice final {
  /// Borrow the semantic payload across all device table lookups.
  CompiledSlice data{};
  /// Interpret class records using the encoded offsets and strides.
  SemanticLayout layout{};
  /// Record the expected number of foreground categories.
  std::uint32_t classes{};

  /// Check class bounds, slice completeness and space for the semantic table prefix.
  [[nodiscard]] bool valid() const noexcept {
    return classes && classes <= MAX_CLASSES && data.complete() && layout.prefix &&
           layout.class_stride && layout.sigma_stride &&
           data.covers(0, layout.class_offset(classes));
  }

  /// Check the requested category and edge count against supported limits.
  [[nodiscard]] bool valid_edges(unsigned category, unsigned count) const noexcept {
    return valid() && category < classes && count <= layout.edge_limit;
  }
#ifdef __CUDACC__
private:
  /// Collect the validated joint and edge locations for one category.
  struct Table {
    /// Count joint entries in the horizontal flip mapping.
    std::uint32_t joints{};
    /// Count connections in this class's skeleton.
    std::uint32_t edges{};
    /// Locate the class's flip indices in bytes.
    std::uint32_t flips_begin{};
    /// Locate the class's edge records in bytes.
    std::uint32_t edges_begin{};
  };

  /// Validate class identity, sizes and offsets before returning a readable keypoint table.
  __device__ bool table(unsigned category, Table& result) const {
    if (category >= classes || classes > MAX_CLASSES ||
        !data.covers(0, layout.class_offset(classes)) || data.value<std::uint32_t>(0) != classes)
      return false;
    const auto record = layout.class_offset(category);
    if (data.value<std::uint32_t>(record + layout.foreground) != category)
      return false;
    result.joints = data.value<std::uint32_t>(record + layout.flip_count);
    result.edges = data.value<std::uint32_t>(record + layout.edge_count);
    result.flips_begin = data.value<std::uint32_t>(record + layout.first_flip);
    result.edges_begin = data.value<std::uint32_t>(record + layout.first_edge);
    const auto sigma = data.value<std::uint32_t>(record + layout.first_sigma);
    const auto flip_end =
        std::uint64_t{result.flips_begin} + std::uint64_t{result.joints} * layout.flip_stride;
    const auto edge_end =
        std::uint64_t{result.edges_begin} + std::uint64_t{result.edges} * layout.edge_stride;
    return result.joints <= layout.joint_limit && result.edges <= layout.edge_limit &&
           result.flips_begin >= layout.class_offset(classes) && flip_end == result.edges_begin &&
           edge_end <= sigma && sigma - edge_end < layout.sigma_stride &&
           sigma % layout.sigma_stride == 0 &&
           data.covers(sigma, std::uint64_t{result.joints} * layout.sigma_stride);
  }

public:
  /// Resolve a joint's reflected ordinal and return false on an invalid class, count or target.
  __device__ bool flip(unsigned category, unsigned count, unsigned ordinal,
                       unsigned& target) const {
    Table entry;
    if (ordinal >= count || !table(category, entry) || entry.joints != count)
      return false;
    target = data.value<std::uint16_t>(entry.flips_begin + ordinal * layout.flip_stride);
    return target < count;
  }

  /// Decode a skeleton link only when its ordinal and both joint indices are valid.
  __device__ bool edge(unsigned category, unsigned count, unsigned ordinal, std::uint16_t& first,
                       std::uint16_t& second) const {
    Table entry;
    if (ordinal >= count || !table(category, entry) || entry.edges != count)
      return false;
    const auto offset = entry.edges_begin + ordinal * layout.edge_stride;
    first = data.value<std::uint16_t>(offset + layout.edge_first);
    second = data.value<std::uint16_t>(offset + layout.edge_second);
    return first < entry.joints && second < entry.joints && first != second;
  }
#endif
};

/// Keep original and donor annotations together with their class semantics.
struct AnnotationSlices final {
  /// Read annotation columns belonging to the primary sample.
  NumericSlice source{};
  /// Read replacement or augmentation annotations from the donor sample.
  NumericSlice donor{};
  /// Share the class vocabulary used to interpret both inputs.
  SemanticSlice semantics{};
};
}  // namespace mmltk::backend::data
