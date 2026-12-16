#pragma once
#include <cstddef>
#include <cstdint>
#ifdef __CUDACC__
#include <cuda_runtime.h>
#endif
#include "src/frameworks/gpu/memory/dma_backing.h"
#include "src/backend/data/compiled/compiled_format.h"
#include "src/backend/data/compiled/compiled_format_limits.h"
#include "src/backend/data/mask_run.h"
namespace mmltk::backend::data {
// Kernel argument. Every non-tail fragment is one full slot. The native
// issuer bounds all planes against useful bytes before exposing the view.
struct CompiledSlice final {
 frameworks::gpu::SourceFragments fragments{};
 std::uint32_t bytes{}, row_stride{}, plane_stride{};
 std::uint64_t sample{}, generation{};
 [[nodiscard]] const float* contiguous() const noexcept { return bytes && bytes <= frameworks::gpu::kDmaSlotBytes ? reinterpret_cast<const float*>(fragments[0]) : nullptr; }
#ifdef __CUDACC__
 __host__ __device__
#endif
  constexpr bool covers(std::uint64_t offset, std::uint64_t length) const noexcept {
  return bytes <= frameworks::gpu::kDmaSourceBytes && offset <= bytes && length <= bytes - offset;
 }
 [[nodiscard]] bool complete() const noexcept {
  if (!generation || !bytes || bytes > frameworks::gpu::kDmaSourceBytes) return false;
  for (unsigned offset = 0; offset < bytes; offset += frameworks::gpu::kDmaSlotBytes)
   if (!fragments[offset / frameworks::gpu::kDmaSlotBytes]) return false;
  return true;
 }
#ifdef __CUDACC__
 __device__ __forceinline__ const std::uint8_t* at(unsigned offset) const { return fragments.at(offset); }
 __device__ __forceinline__ float pixel(unsigned element) const { return *reinterpret_cast<const float*>(at(element * sizeof(float))); }
 template <typename T>
 __device__ __forceinline__ T value(std::uint64_t position) const {
  static_assert(sizeof(T) <= frameworks::gpu::kDmaSlotBytes);
  if (!covers(position, sizeof(T))) return {};
  const auto offset = static_cast<unsigned>(position);
  if (!fragments[offset / frameworks::gpu::kDmaSlotBytes] || !fragments[(offset + sizeof(T) - 1) / frameworks::gpu::kDmaSlotBytes]) return {};
  T result{};
  auto* out = reinterpret_cast<std::uint8_t*>(&result);
#pragma unroll
  for (unsigned i = 0; i < sizeof(T); ++i) out[i] = *at(offset + i);
  return result;
 }
#endif
};
// Byte offsets are projected from the admitted annotation layout, never
// from CUDA ABI padding or a second persisted format.
struct NumericSlice final {
 CompiledSlice data{};
 unsigned labels{}, runs{}, spans{}, joints{}, instances{}, run_count{}, joint_count{};
 [[nodiscard]] bool valid() const noexcept {
  return data.complete() && data.covers(labels, instances * sizeof(PackedInstance)) && data.covers(runs, run_count * sizeof(RLEPair)) &&
         (!joint_count || (data.covers(spans, instances * sizeof(PackedJointSpan)) && data.covers(joints, joint_count * sizeof(PackedKeypoint))));
 }
#ifdef __CUDACC__
 __device__ PackedInstance instance(unsigned ordinal) const { return ordinal < instances ? data.value<PackedInstance>(labels + ordinal * sizeof(PackedInstance)) : PackedInstance{}; }
 __device__ RLEPair run(const PackedInstance& label, unsigned index) const {
  const auto first = label.mask_rle_offset / sizeof(RLEPair);
  if (index >= label.mask_rle_pairs || label.mask_rle_offset % sizeof(RLEPair) || first > run_count || label.mask_rle_pairs > run_count - first) return {};
  return data.value<RLEPair>(runs + (first + index) * sizeof(RLEPair));
 }
 __device__ PackedJointSpan joint_span(unsigned ordinal, unsigned capacity) const {
  if (!joint_count || ordinal >= instances) return {};
  const auto span = data.value<PackedJointSpan>(spans + ordinal * sizeof(PackedJointSpan));
  if (span.reserved || span.count > capacity || span.offset > joint_count || span.count > joint_count - span.offset ||
      !data.covers(joints + span.offset * sizeof(PackedKeypoint), span.count * sizeof(PackedKeypoint)))
   return {};
  return span;
 }
 __device__ PackedKeypoint point(const PackedJointSpan& span, unsigned index) const {
  if (index >= span.count || span.offset > joint_count || span.count > joint_count - span.offset) return {};
  return data.value<PackedKeypoint>(joints + (span.offset + index) * sizeof(PackedKeypoint));
 }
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
 __device__ void pack_mask(const PackedInstance& label, std::int64_t* output, unsigned words) const {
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
    if (item.start >= (i + 1) * 64U) break;
    const auto low = item.start > i * 64U ? item.start - i * 64U : 0U;
    const auto high = min(item.start + item.length - i * 64U, 64U);
    if (high > low) packed |= (~std::uint64_t{} >> (64U - high)) & (~std::uint64_t{} << low);
   }
   output[i] = static_cast<std::int64_t>(packed);
  }
 }
#endif
};
struct SemanticSlice final {
 CompiledSlice data{};
 SemanticLayout layout{};
 std::uint32_t classes{};
 [[nodiscard]] bool valid() const noexcept {
  return classes && classes <= MAX_CLASSES && data.complete() && layout.prefix && layout.class_stride && layout.sigma_stride && data.covers(0, layout.class_offset(classes));
 }
 [[nodiscard]] bool valid_edges(unsigned category, unsigned count) const noexcept { return valid() && category < classes && count <= layout.edge_limit; }
#ifdef __CUDACC__
private:
 struct Table {
  std::uint32_t joints{}, edges{}, flips_begin{}, edges_begin{};
 };
 __device__ bool table(unsigned category, Table& result) const {
  if (category >= classes || classes > MAX_CLASSES || !data.covers(0, layout.class_offset(classes)) || data.value<std::uint32_t>(0) != classes) return false;
  const auto record = layout.class_offset(category);
  if (data.value<std::uint32_t>(record + layout.foreground) != category) return false;
  result.joints = data.value<std::uint32_t>(record + layout.flip_count);
  result.edges = data.value<std::uint32_t>(record + layout.edge_count);
  result.flips_begin = data.value<std::uint32_t>(record + layout.first_flip);
  result.edges_begin = data.value<std::uint32_t>(record + layout.first_edge);
  const auto sigma = data.value<std::uint32_t>(record + layout.first_sigma);
  const auto flip_end = std::uint64_t{result.flips_begin} + std::uint64_t{result.joints} * layout.flip_stride;
  const auto edge_end = std::uint64_t{result.edges_begin} + std::uint64_t{result.edges} * layout.edge_stride;
  return result.joints <= layout.joint_limit && result.edges <= layout.edge_limit && result.flips_begin >= layout.class_offset(classes) && flip_end == result.edges_begin && edge_end <= sigma &&
         sigma - edge_end < layout.sigma_stride && sigma % layout.sigma_stride == 0 && data.covers(sigma, std::uint64_t{result.joints} * layout.sigma_stride);
 }

public:
 __device__ bool flip(unsigned category, unsigned count, unsigned ordinal, unsigned& target) const {
  Table entry;
  if (ordinal >= count || !table(category, entry) || entry.joints != count) return false;
  target = data.value<std::uint16_t>(entry.flips_begin + ordinal * layout.flip_stride);
  return target < count;
 }
 __device__ bool edge(unsigned category, unsigned count, unsigned ordinal, std::uint16_t& first, std::uint16_t& second) const {
  Table entry;
  if (ordinal >= count || !table(category, entry) || entry.edges != count) return false;
  const auto offset = entry.edges_begin + ordinal * layout.edge_stride;
  first = data.value<std::uint16_t>(offset + layout.edge_first);
  second = data.value<std::uint16_t>(offset + layout.edge_second);
  return first < entry.joints && second < entry.joints && first != second;
 }
#endif
};
struct AnnotationSlices final {
 NumericSlice source{}, donor{};
 SemanticSlice semantics{};
};
}  // namespace mmltk::backend::data
