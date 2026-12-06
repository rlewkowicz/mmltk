#include "detail/training_sample_image_cuda.h"
#include "detail/raster_math.cuh"
namespace mmltk::backend::imaging::raster::detail {
namespace {
__device__ bool inside(unsigned x,unsigned y,assist::Rect r) {
 return x>=r.x && y>=r.y && x-r.x<r.width && y-r.y<r.height;
}
__global__ void pack_rgb(assist::Image input,SampleCanvas output,std::uint8_t* rgb) {
 const auto index=blockIdx.x*blockDim.x+threadIdx.x;
 if(index>=output.width*output.height) return;
 const auto x=index%output.width,y=index/output.width;
 auto* dst=rgb+3ULL*index;
 const auto r=output.content;
 if (!inside(x,y,r)) {dst[0]=dst[1]=dst[2]=0;return;}
 const auto load=[&](int sx,int sy,int c){return math::pitched_pixel_ptr(input.pixels,input.pitch,sx,sy,input.channels)[input.channels==3 ? 2-c:c];};
 if (r.width==input.width && r.height==input.height) {
  for(int c=0;c<3;++c) dst[c]=load(x-r.x,y-r.y,c);
  return;
 }
 const float sx=fminf(float(input.width-1),fmaxf(0.f,(float(x-r.x)+.5f)*input.width/r.width-.5f));
 const float sy=fminf(float(input.height-1),fmaxf(0.f,(float(y-r.y)+.5f)*input.height/r.height-.5f));
 const int left=int(sx),top=int(sy),right=min(left+1,input.width-1),bottom=min(top+1,input.height-1);
 for (int c=0;c<3;++c) {
  const float a=load(left,top,c)+(sx-left)*(float(load(right,top,c))-load(left,top,c));
  const float b=load(left,bottom,c)+(sx-left)*(float(load(right,bottom,c))-load(left,bottom,c));
  dst[c]=static_cast<std::uint8_t>(a+(sy-top)*(b-a)+.5f);
 }
}
__global__ void pack_mask(assist::Candidate mask,unsigned sw,unsigned sh,SampleCanvas output,unsigned* count,MaskWord* words) {
 const unsigned index=blockIdx.x*blockDim.x+threadIdx.x;
 const unsigned x=index%output.width,y=index/output.width;
 const auto content=output.content,r=mask.placement;
 bool on=false;
 if (index<output.width*output.height && inside(x,y,content)) {
  const unsigned sx=((2ULL*(x-content.x)+1)*sw)/(2ULL*content.width);
  const unsigned sy=((2ULL*(y-content.y)+1)*sh)/(2ULL*content.height);
  if(inside(sx,sy,r)) {
   const auto px=sx-r.x,py=sy-r.y;
   on=mask.binary ? mask.binary[std::size_t(py)*r.width+px]!=0 : mask.logits.contains(0,px,py,r.width,r.height);
  }
 }
 const auto bits=__ballot_sync(0xffffffffU,on);
 if (!(threadIdx.x%32) && bits) words[atomicAdd(count,1U)]={index,bits};
}
}
cudaError_t pack_training_rgb(assist::Image src,SampleCanvas dst,std::uint8_t* rgb,cudaStream_t stream) {
 pack_rgb<<<(dst.width*dst.height+255)/256,256,0,stream>>>(src,dst,rgb);
 return cudaGetLastError();
}
cudaError_t pack_training_mask(assist::Candidate mask,unsigned sw,unsigned sh,SampleCanvas dst,unsigned* count,MaskWord* words,cudaStream_t stream) {
 pack_mask<<<(dst.width*dst.height+255)/256,256,0,stream>>>(mask,sw,sh,dst,count,words);
 return cudaGetLastError();
}
}
