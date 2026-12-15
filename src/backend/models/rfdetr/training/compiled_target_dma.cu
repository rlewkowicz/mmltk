#include "detail/compiled_target_dma.h"
#include <cuda_runtime.h>
namespace mmltk::backend::models::rfdetr {
namespace {
__global__ void project(TargetProjection p,TargetDestination destination) {
 const auto label=p.source.instance(p.ordinal);
 if (!threadIdx.x) {
  destination.joint_counts[p.row]=p.source.joint_count?p.source.data.value<data::PackedJointSpan>(p.source.spans+p.ordinal*sizeof(data::PackedJointSpan)).count:0;
  destination.labels[p.row]=label.class_id;
  if (destination.occluder) {
   destination.occluder[p.row]=p.occluder;
   destination.erasures[p.row]=p.erasure;
   for (unsigned i=0;i<6;++i) {
    destination.inverse[p.row*6+i]=p.inverse[i];
    destination.occlusion[p.row*6+i]=p.donor?static_cast<float>(i==0 || i==4):p.paste_inverse[i];
   }
  }
 }
 compiled_annotation::support(p,label,[&](compiled_annotation::Box box,float area){
  destination.area[p.row]=area;
  auto* out=destination.boxes+4*p.row;
  out[0]=(box.x0+box.x1)*.5F;
  out[1]=(box.y0+box.y1)*.5F;
  out[2]=box.x1-box.x0;
  out[3]=box.y1-box.y0;
 });
 if (destination.masks) p.source.pack_mask(label,destination.masks+p.row*p.words,p.words);
 compiled_annotation::joints(p,[&](unsigned target,float x,float y,data::catalog::KeypointVisibility visibility){
  auto* out=destination.joints+(p.row*p.joint_capacity+target)*3;
  out[0]=x/p.width;
  out[1]=y/p.height;
  out[2]=static_cast<float>(visibility);
 },label);
}
}  // namespace
cudaError_t project_compiled_target(TargetProjection p,TargetDestination destination,cudaStream_t stream) noexcept {
 if (p.width<=0 || p.height<=0 || p.row<0 || p.ordinal>=p.source.instances || (p.has_paste && p.paste_ordinal>=p.paste.instances) ||
     !destination.boxes || !destination.area || !destination.labels || !destination.joint_counts ||
     (p.horizontal_flip && p.source.joint_count && !p.semantics.bytes)) return cudaErrorInvalidValue;
 project<<<1,256,0,stream>>>(p,destination);
 return cudaGetLastError();
}
}  // namespace mmltk::backend::models::rfdetr
