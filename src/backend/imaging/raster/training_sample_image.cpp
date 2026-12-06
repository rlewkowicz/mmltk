#include "training_sample_image.h"
#include "detail/assist_image_views.h"
#include "detail/training_sample_image_cuda.h"
#include "src/backend/imaging/resample/image_resize_cuda.h"
#include "src/frameworks/gpu/cuda/cuda_error.h"
#include "src/frameworks/gpu/cuda/cuda_context_scope.h"
#include "src/frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "src/frameworks/gpu/image/image_buffer.h"
#include "src/frameworks/gpu/memory/pinned_host_buffer.h"
#include "src/common/io/checked_png.h"
#include "src/common/system/execution_policy.h"
#include <algorithm>
#include <tuple>
#include <bit>
#include <cstdio>
#include <utility>
namespace mmltk::backend::imaging::raster {
namespace gpu=frameworks::gpu;
namespace {
using gpu::ensure_cuda_ok;
bool shrink_only(const data::SampleGeometry& g) {
 const auto r=g.content;
 return r.resized_width<=g.source.width && r.resized_height<=g.source.height &&
        (r.resized_width<g.source.width || r.resized_height<g.source.height);
}
struct Allocation {
 std::uint8_t* bytes{};
 std::size_t size{};
 void Release() {
  if (bytes) ensure_cuda_ok(cudaFree(bytes),"release training sample CUDA allocation");
  bytes=nullptr;
  size=0;
 }
 void Reserve(std::size_t requested) {
  if(requested<=size) return;
  Release();
  ensure_cuda_ok(cudaMalloc(reinterpret_cast<void**>(&bytes),requested),"allocate training sample storage");
  size=requested;
 }
};
}
struct TrainingSampleImage::Impl final : std::enable_shared_from_this<Impl> {
 explicit Impl(gpu::DeviceContext owner,std::size_t worker) : context(std::move(owner)) {
  if(const auto* execution=context.execution()) {
   const auto& placement=execution->placement;
   policy.emplace(common::system::ExecutionPolicyRequest{placement.cpus,"live-sample-gpu",worker,placement.numa_node,-10,false});
  }
 }
 gpu::DeviceContext context;
 std::optional<common::system::PreparedExecutionPolicy> policy;
 std::optional<std::tuple<VisualExtent,VisualExtent,resample::ImageResizeMode>> geometry;
 std::optional<gpu::ImageStream> stream;
 gpu::TerminalCudaRetirementOwner retirement{2};
 gpu::TerminalCudaRetirementLease lease=gpu::ReserveTerminalCudaLease(retirement);
 std::optional<resample::GpuPerceptualDownscaler> scale;
 std::unique_ptr<gpu::PinnedHostBuffer> pinned,compact;
 Allocation target,converted,words;
 AssistLease pixels,masks;
 void Seal() noexcept {
  if (!lease) return;
  pixels.Quarantine();
  masks.Quarantine();
  std::fputs("Training sample CUDA resources could not settle\n",stderr);
  std::move(lease).Install(gpu::TerminalCudaCustody::Share(shared_from_this()),cudaErrorUnknown);
 }
 template<class F> decltype(auto) Bound(F&& operation) {
  if (!lease) throw std::runtime_error("Training sample device is retired");
  gpu::CudaContextScope scope({this,[](void* ptr) noexcept {static_cast<Impl*>(ptr)->Seal();}});
  return scope.Run([&]() -> decltype(auto) {context.Bind();return operation();});
 }
 void ReleaseWorkspace() {
  scale.reset();
  target.Release();
  converted.Release();
  words.Release();
  if(pinned) gpu::ensure_cuda_driver_ok(pinned->ReleaseSettled(),"release training RGB pages");
  if(compact) gpu::ensure_cuda_driver_ok(compact->ReleaseSettled(),"release training mask pages");
 }
 std::unique_ptr<gpu::PinnedHostBuffer> NewPinned() const {
  if(const auto* execution=context.execution()) {
   CUcontext active{};
   gpu::ensure_cuda_driver_ok(cuCtxGetCurrent(&active),"resolve training page registration context");
   return std::make_unique<gpu::PinnedHostBuffer>(active,execution->placement,true);
  }
  return gpu::PinnedHostBuffer::ForCurrentDevice();
 }
 void Open() {
  if (!stream) stream.emplace(context);
  if (!pinned) pinned=NewPinned();
 }
};
std::size_t TrainingSampleImage::WorkspaceBytes(const data::SampleGeometry& g) {
 const auto pixels=std::size_t(g.target.width)*g.target.height;
 common::io::validate_png_extent(g.target.width,g.target.height,3,0,"training sample");
 const auto rgb=pixels*3;
 const auto words=sizeof(unsigned)+(pixels+31)/32*sizeof(detail::MaskWord);
 // The same geometry can gain masks later. Reserve both device and pinned
 // high-water buffers at their possible size, plus page rounding.
 auto bytes=2*(rgb+words)+6*65536U;
 if(shrink_only(g)) {
  bytes+=std::size_t(g.source.width)*g.source.height*3;
  bytes+=resample::GpuPerceptualDownscaler::WorkspaceBytes(g.content.resized_width,g.content.resized_height);
 }
 return bytes;
}
TrainingSampleImage::TrainingSampleImage(gpu::DeviceContext context,std::size_t worker):impl_(std::make_shared<Impl>(std::move(context),worker)){}
TrainingSampleImage::~TrainingSampleImage() {
 auto& s=*impl_;
 if (!s.lease || !s.stream) return;
 try {
  s.Bound([&] {
   s.ReleaseWorkspace();
   s.stream.reset();
  });
 } catch (...) {s.Seal();}
}
TrainingSampleImage::Read TrainingSampleImage::Prepare(AssistImage image,const data::SampleGeometry& geometry,std::span<const AssistInstance> masks,AssistLease custody) {
 auto& s=*impl_;
 std::optional<common::system::ScopedExecutionPolicy> placement;
 if(s.policy) placement.emplace(*s.policy);
 return s.Bound([&] {
 const auto key=std::tuple{geometry.source,geometry.target,geometry.mode};
 if(s.geometry!=key) {
  s.ReleaseWorkspace();
  s.geometry=key;
 }
 s.Open();
 const auto plane=detail::plane(image,s.context.device());
 if (geometry.source!=VisualExtent{unsigned(plane.width),unsigned(plane.height)}) throw std::invalid_argument("Training crop differs from image");
 const auto t=geometry.target;
 const auto g=geometry.content;
 common::io::validate_png_extent(t.width,t.height,3,0,"training sample");
 const auto pixels=std::size_t(t.width)*t.height,bytes=pixels*3;
 const auto from=geometry.source;
 const detail::SampleCanvas canvas{t.width,t.height,{g.offset_x,g.offset_y,g.resized_width,g.resized_height}};
 const auto native=reinterpret_cast<cudaStream_t>(s.stream->native_handle());
 s.target.Reserve(bytes);
 s.pinned->ensure_bytes(bytes);
 Read result{{static_cast<const std::uint8_t*>(s.pinned->data()),bytes},{}};
 result.masks.reserve(masks.size());
 const bool shrink=shrink_only(geometry);
 if(shrink) {
  if (!s.scale) s.scale.emplace(s.context,s.retirement);
  s.converted.Reserve(std::size_t(from.width)*from.height*3);
 }
 s.pixels=std::move(image.custody);
 s.masks=std::move(custody);
 try {
  if(image.ready_event) s.stream->AwaitEvent(image.ready_event);
  if (shrink) {
   ensure_cuda_ok(detail::pack_training_rgb(plane,{from.width,from.height,{0,0,from.width,from.height}},s.converted.bytes,native),"pack perceptual training source");
   const auto pitch=std::size_t(t.width)*3;
   const auto offset=pitch*g.offset_y+std::size_t(g.offset_x)*3;
   if (g.resized_width!=t.width || g.resized_height!=t.height) ensure_cuda_ok(cudaMemsetAsync(s.target.bytes,0,bytes,native),"clear training letterbox");
   s.scale->downscale({s.converted.bytes,{from.width,from.height,std::size_t(from.width)*3,0,s.converted.size}},
    {s.target.bytes+offset,{g.resized_width,g.resized_height,pitch,0,bytes-offset}},native,impl_,impl_);
  } else ensure_cuda_ok(detail::pack_training_rgb(plane,canvas,s.target.bytes,native),"prepare clean training RGB");
  ensure_cuda_ok(cudaMemcpyAsync(s.pinned->data(),s.target.bytes,bytes,cudaMemcpyDeviceToHost,native),"download clean training RGB");
  std::size_t total_runs{};
  for (const auto& instance:masks) {
   auto& runs=result.masks.emplace_back();
   if(!instance.mask) continue;
   if(!s.masks) throw std::invalid_argument("Training mask custody is missing");
   const auto mask=detail::candidate(instance,from);
   const auto capacity=(pixels+31)/32;
   const auto size=sizeof(unsigned)+capacity*sizeof(detail::MaskWord);
   s.words.Reserve(size);
   if (!s.compact) s.compact=s.NewPinned();
   s.compact->ensure_bytes(size);
   auto* count=reinterpret_cast<unsigned*>(s.words.bytes);
   auto* device_words=reinterpret_cast<detail::MaskWord*>(count+1);
   auto* host_count=static_cast<unsigned*>(s.compact->data());
   auto* host_words=reinterpret_cast<detail::MaskWord*>(host_count+1);
   ensure_cuda_ok(cudaMemsetAsync(count,0,sizeof(unsigned),native),"reset training mask count");
   ensure_cuda_ok(detail::pack_training_mask(mask,from.width,from.height,canvas,count,device_words,native),"project training mask");
   ensure_cuda_ok(cudaMemcpyAsync(host_count,count,sizeof(unsigned),cudaMemcpyDeviceToHost,native),"read training mask count");
   s.stream->Synchronize();
   const auto n=*host_count;
   if(n>capacity) throw std::runtime_error("Training mask count exceeds canvas");
   runs.emplace();
   if (!n) continue;
   ensure_cuda_ok(cudaMemcpyAsync(host_words,device_words,n*sizeof(*host_words),cudaMemcpyDeviceToHost,native),"read occupied training mask words");
   s.stream->Synchronize();
   std::ranges::sort(std::span(host_words,n),{},&detail::MaskWord::offset);
   for(const auto word:std::span(host_words,n)) {
    auto bits=word.bits;
    while(bits) {
     const unsigned begin=std::countr_zero(bits),length=std::countr_one(bits>>begin);
     const auto start=word.offset+begin;
     if (!runs->empty() && runs->back().start+runs->back().length==start) runs->back().length+=length;
     else {
      if (runs->size()==UINT16_MAX || ++total_runs>maximum_mask_runs) throw std::length_error("Training mask run capacity exceeded");
      runs->push_back({start,length});
     }
     bits=begin+length==32 ? 0U : bits & (~0U<<(begin+length));
    }
   }
  }
  s.stream->Synchronize();
  if(shrink) s.scale->finish();
 } catch(...) {
  const auto failure=std::current_exception();
  if (!s.stream->Settle().completion_reached) {
   s.Seal();
  } else {
   s.pixels={};s.masks={};
   if(shrink) s.scale->finish();
  }
  std::rethrow_exception(failure);
 }
 s.pixels={};s.masks={};
 return result;
 });
}
}
