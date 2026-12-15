#pragma once
#include <cstddef>
#include <cstdint>
#ifdef __CUDACC__
#include <cuda_runtime.h>
#endif
#include "src/frameworks/gpu/memory/dma_backing.h"
#include "src/backend/data/compiled/compiled_format.h"

namespace mmltk::backend::data {
// Kernel argument. Every non-tail fragment is one full slot. The native
// issuer bounds all planes against useful bytes before exposing the view.
struct CompiledSlice final {
 frameworks::gpu::SourceFragments fragments{};
 std::uint32_t bytes{}, row_stride{}, plane_stride{};
 std::uint64_t sample{}, generation{};
 [[nodiscard]] const float* contiguous() const noexcept {
  return bytes && bytes<=frameworks::gpu::kDmaSlotBytes ? reinterpret_cast<const float*>(fragments[0]) : nullptr;
 }
#ifdef __CUDACC__
 __device__ __forceinline__ const std::uint8_t* at(unsigned offset) const {
  return fragments.at(offset);
 }
 __device__ __forceinline__ float pixel(unsigned element) const {
  return *reinterpret_cast<const float*>(at(element*sizeof(float)));
 }
 template<typename T> __device__ __forceinline__ T value(unsigned offset) const {
  T result{};
  auto* out=reinterpret_cast<std::uint8_t*>(&result);
  #pragma unroll
  for (unsigned i=0;i<sizeof(T);++i) out[i]=*at(offset+i);
  return result;
 }
#endif
};
// Byte offsets are projected from the admitted annotation layout, never
// from CUDA ABI padding or a second persisted format.
struct NumericSlice final {
 CompiledSlice data{};
 unsigned labels{},runs{},spans{},joints{},instances{},run_count{},joint_count{};
#ifdef __CUDACC__
 __device__ PackedInstance instance(unsigned ordinal) const {
  return ordinal<instances?data.value<PackedInstance>(labels+ordinal*sizeof(PackedInstance)):PackedInstance{};
 }
 __device__ RLEPair run(const PackedInstance& label,unsigned index) const {
  const auto offset=label.mask_rle_offset+index*sizeof(RLEPair);
  return index<label.mask_rle_pairs && offset<static_cast<std::uint64_t>(run_count)*sizeof(RLEPair)?data.value<RLEPair>(runs+offset):RLEPair{};
 }
 __device__ bool contains(const PackedInstance& label,unsigned pixel) const {
  unsigned first=0,end=label.mask_rle_pairs;
  while (first<end) {
   const auto middle=(first+end)/2;
   const auto item=run(label,middle);
   if (pixel<item.start) end=middle;
   else if (pixel-item.start<item.length) return true;
   else first=middle+1;
  }
  return false;
 }
 __device__ void pack_mask(const PackedInstance& label,std::int64_t* output,unsigned words) const {
  // One block owns this output row. Fill independent words even when
  // several adjacent runs share the same word.
  for (unsigned i=threadIdx.x;i<words;i+=blockDim.x) {
   std::uint64_t packed{};
   unsigned first=0,end=label.mask_rle_pairs;
   while (first<end) {
    const unsigned middle=(first+end)/2;
    const auto item=run(label,middle);
    if (static_cast<std::uint64_t>(item.start)+item.length<=i*64U) first=middle+1;
    else end=middle;
   }
   for (unsigned j=first;j<label.mask_rle_pairs;++j) {
    const auto item=run(label,j);
    if (item.start>=(i+1)*64U) break;
    const auto low=item.start>i*64U?item.start-i*64U:0U;
    const auto high=min(item.start+item.length-i*64U,64U);
    if (high>low) packed|=(~std::uint64_t{}>>(64U-high))&(~std::uint64_t{}<<low);
   }
   output[i]=static_cast<std::int64_t>(packed);
  }
 }
#endif
};
}  // namespace mmltk::backend::data
