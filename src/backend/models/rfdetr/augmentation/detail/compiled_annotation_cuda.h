#pragma once
#include <cuda_runtime_api.h>
#include <cmath>
#include <stdexcept>
#ifdef __CUDACC__
#include "src/backend/models/rfdetr/augmentation/spatial_erasure.h"
#include "src/backend/imaging/sampling.h"
#endif
#include <cstdint>
#include "src/backend/data/loading/compiled_slice.h"
#include "src/backend/models/rfdetr/augmentation/gpu_augment_types.h"
namespace mmltk::backend::models::rfdetr {
// Host control names selected ordinals and the already drawn transformations.
// Numeric inputs remain on the reader's verified device ranges.
struct TargetProjection final {
 data::NumericSlice source{},paste{};
 data::CompiledSlice semantics{};
 unsigned ordinal{},paste_ordinal{},class_stride{},flip_offset{},joint_capacity{},words{};
 int width{},height{};
 std::int64_t row{},occluder=-1;
 bool donor{},changed{},horizontal_flip{},has_paste{},paste_masked{};
 float forward[6]{1,0,0,0,1,0},inverse[6]{1,0,0,0,1,0},paste_inverse[6]{1,0,0,0,1,0};
 AugmentationSpatialErasure erasure{};
 void use_donor() {
  donor=true;
  source=paste;
  ordinal=paste_ordinal;
  for (unsigned i=0;i<6;++i) inverse[i]=paste_inverse[i];
  const float det=inverse[0]*inverse[4]-inverse[1]*inverse[3];
  if (!std::isfinite(det) || !det) throw std::invalid_argument("singular donor transform");
  forward[0]=inverse[4]/det;
  forward[1]=-inverse[1]/det;
  forward[3]=-inverse[3]/det;
  forward[4]=inverse[0]/det;
  forward[2]=-(forward[0]*inverse[2]+forward[1]*inverse[5]);
  forward[5]=-(forward[3]*inverse[2]+forward[4]*inverse[5]);
 }
};
#ifdef __CUDACC__
namespace compiled_annotation {
namespace sampling=imaging::sampling;
using data::PackedInstance;
struct Box { float x0,y0,x1,y1; };
__device__ inline Box box_of(const PackedInstance& label,const TargetProjection& p) {
 const float sx=1.F/p.width,sy=1.F/p.height;
 return {label.bbox_x1*sx,label.bbox_y1*sy,label.bbox_x2*sx,label.bbox_y2*sy};
}
__device__ inline Box transform(Box input,const float* forward) {
 Box output{1,1,0,0};
 for (unsigned i=0;i<4;++i) {
  const auto q=sampling::affine_point(forward,i&1?input.x1:input.x0,i&2?input.y1:input.y0);
  output.x0=fminf(output.x0,q.x); output.x1=fmaxf(output.x1,q.x);
  output.y0=fminf(output.y0,q.y); output.y1=fmaxf(output.y1,q.y);
 }
 return {fmaxf(0.F,output.x0),fmaxf(0.F,output.y0),fminf(1.F,output.x1),fminf(1.F,output.y1)};
}
__device__ inline bool contains(const TargetProjection& p,const data::NumericSlice& slice,const PackedInstance& label,const float* inverse,float x,float y,bool use_runs) {
 const auto q=sampling::affine_point(inverse,x,y);
 if (q.x<0 || q.y<0 || q.x>1 || q.y>1) return false;
 if (use_runs && label.mask_rle_pairs)
  return slice.contains(label,sampling::support_pixel_index(q.y,p.height)*p.width+sampling::support_pixel_index(q.x,p.width));
 const auto box=box_of(label,p);
 return q.x>=box.x0 && q.x<=box.x1 && q.y>=box.y0 && q.y<=box.y1;
}
__device__ inline bool pasted(const TargetProjection& p,float x,float y) {
 if (!p.has_paste || p.donor) return false;
 const auto label=p.paste.instance(p.paste_ordinal);
 return (!p.paste_masked || label.mask_rle_pairs) && contains(p,p.paste,label,p.paste_inverse,x,y,p.paste_masked);
}
template<typename Emit> __device__ inline void joints(const TargetProjection& p,Emit emit,const PackedInstance& label) {
 const auto range=p.source.joint_count?p.source.data.value<data::PackedJointSpan>(p.source.spans+p.ordinal*sizeof(data::PackedJointSpan)):data::PackedJointSpan{};

 for (unsigned i=threadIdx.x;i<range.count;i+=blockDim.x) {
  if (i+range.offset>=p.source.joint_count) continue;
  const auto point=p.source.data.value<data::PackedKeypoint>(p.source.joints+(i+range.offset)*sizeof(data::PackedKeypoint));
  if (point.visibility==data::catalog::KeypointVisibility::Unannotated) continue;
  unsigned target=i;
  if (p.horizontal_flip && !p.donor) {
   const auto table=p.semantics.value<std::uint32_t>(sizeof(std::uint32_t)+label.class_id*p.class_stride+p.flip_offset);
   if (table>=p.semantics.bytes || (i+1)*sizeof(std::uint16_t)>p.semantics.bytes-table) continue;
   target=p.semantics.value<std::uint16_t>(table+i*sizeof(std::uint16_t));
  }
  if (target>=p.joint_capacity) continue;
  const float x=point.x/p.width,y=point.y/p.height;
  if (p.donor && !p.paste_masked) {
   const auto box=box_of(label,p);
   if (x<box.x0 || x>box.x1 || y<box.y0 || y>box.y1) continue;
  }
  const auto q=sampling::affine_point(p.forward,x,y);
  if (!isfinite(q.x) || !isfinite(q.y) || q.x<0 || q.x>1 || q.y<0 || q.y>1) continue;
  const auto occluded=pasted(p,q.x,q.y) || augment_math::erases_sample(p.erasure,q.x,q.y,p.width,p.height);
  emit(target,q.x*p.width,q.y*p.height,occluded?data::catalog::KeypointVisibility::Occluded:point.visibility);
 }
}

template<typename Emit> __device__ inline void support(const TargetProjection& p,const PackedInstance& label,Emit emit) {
 const auto original=box_of(label,p);
 auto box=transform(original,p.forward);
 const bool masked=(label.flags&data::kAnnotationMask) && (!p.donor || p.paste_masked);
 const bool raster=p.donor || (p.has_paste && (!p.paste_masked || p.paste.instance(p.paste_ordinal).mask_rle_pairs)) || p.erasure.rectangular || p.erasure.dropout_probability>0;
 __shared__ unsigned min_x,min_y,max_x,max_y,area;
 if (!threadIdx.x) {
  min_x=p.width; min_y=p.height; max_x=max_y=area=0;

 }
 __syncthreads();
 if (!p.changed) {
  unsigned pixels{};
  for (unsigned i=threadIdx.x;i<label.mask_rle_pairs;i+=blockDim.x) pixels+=p.source.run(label,i).length;
  if (pixels) atomicAdd(&area,pixels);
 } else if (raster || label.mask_rle_pairs) {
  unsigned x0=p.width,y0=p.height,x1=0,y1=0,pixels{};
  for (unsigned i=threadIdx.x;i<static_cast<unsigned>(p.width*p.height);i+=blockDim.x) {
   const auto x=i%p.width,y=i/p.width;
   const auto nx=sampling::normalized_pixel_center(x,p.width),ny=sampling::normalized_pixel_center(y,p.height);
   if (augment_math::erases_pixel(p.erasure,x,y,p.width,p.height) ||
       !contains(p,p.source,label,p.inverse,nx,ny,!p.donor || p.paste_masked) || pasted(p,nx,ny)) continue;
   ++pixels;
   x0=min(x0,x); y0=min(y0,y); x1=max(x1,x+1); y1=max(y1,y+1);
  }
  if (pixels) { atomicAdd(&area,pixels); atomicMin(&min_x,x0); atomicMin(&min_y,y0); atomicMax(&max_x,x1); atomicMax(&max_y,y1); }
 }
 __syncthreads();
 if (!threadIdx.x) {
  if (raster && area) box={float(min_x)/p.width,float(min_y)/p.height,float(max_x)/p.width,float(max_y)/p.height};
  const auto raw=p.changed?box:original;
  const auto continuous=fmaxf(0.F,raw.x1-raw.x0)*fmaxf(0.F,raw.y1-raw.y0)*p.width*p.height;
  emit(box,masked && !label.mask_rle_pairs?0.F:raster || label.mask_rle_pairs?static_cast<float>(area):continuous);
 }
}
}  // namespace compiled_annotation
#endif
}  // namespace mmltk::backend::models::rfdetr
