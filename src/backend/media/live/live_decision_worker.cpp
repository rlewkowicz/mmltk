#include "detail/live_decision_worker.h"
#include "src/frameworks/gpu/cuda/cuda_error.h"
#include "src/frameworks/gpu/cuda/cuda_context_scope.h"
#include <algorithm>
#include <map>
#include <stdexcept>
#include <cmath>
import mmltk.backend.imaging.raster;
namespace mmltk::backend::media::live {
namespace raster = imaging::raster;
namespace {
struct AssistSource {
 DeviceFrameLease frame;
 std::shared_ptr<LiveCudaReleaseStatus> run;
 void Quarantine() noexcept { run->record(cudaErrorUnknown); }
};
raster::AssistInstance instance(const LiveAnalysisRegion& region, std::size_t i) {
 raster::AssistInstance item{.box=region.boxes_xyxy[i]};
 const auto& r = region.source_region;
 for (auto axis : {0,2}) {
  item.box[axis] += static_cast<float>(r.x);
  item.box[axis+1] += static_cast<float>(r.y);
 }
 if (region.masks_available) {
  const auto& mask = region.masks.plane;
  item.mask_bytes = mask.shape.bytes(mask.element_type,1);
  item.mask = reinterpret_cast<const void*>(mask.address + i * item.mask_bytes);
  item.mask_extent = {mask.shape.extents[2],mask.shape.extents[1]};
  item.placement = {r.x,r.y,r.width,r.height};
  using E = ml::runtime::AnalysisElementType;
  item.format = mask.element_type == E::Uint8 ? raster::AssistMaskFormat::Binary8 : mask.element_type == E::Float16 ? raster::AssistMaskFormat::Logits16 : raster::AssistMaskFormat::Logits32;
 }
 return item;
}
void retain_preview(LiveAssistPlane& plane, const DeviceFrameView& source, float opacity, raster::AssistDeviceResult result, cudaStream_t stream) {
 const auto pitch = std::size_t{source.width} * 4;
 const auto bytes = pitch * source.height;
 if (result.heatmap_rgba) {
  gpu::ensure_cuda_ok(cudaMemcpyAsync(plane.rgba, result.heatmap_rgba, bytes, cudaMemcpyDeviceToDevice, stream), "retain Live assist heatmap");
  return;
 }
 gpu::ensure_cuda_ok(cudaMemsetAsync(plane.rgba, 0, bytes, stream), "clear Live selection preview");
 const raster::MaskRgbaWork mask{
  .overlay = {plane.rgba, pitch, static_cast<int>(source.width), static_cast<int>(source.height)},
  .mask = result.selection,
  .color = {255, 255, 255, static_cast<std::uint8_t>(std::lround(opacity*255))},
  .stream = {stream}
 };
 gpu::ensure_cuda_ok(static_cast<cudaError_t>(raster::raster_mask_rgba(mask)), "retain Live selection preview");
}
}
std::shared_ptr<LiveAssistPlane> LiveDecisionWorker::ReservePreview(std::size_t bytes) {
 auto next = std::ranges::find_if(previews_, [](const auto& slot) { return slot.use_count() == 1; });
 if (next == previews_.end()) {
  if (previews_.size() == 4) throw std::length_error("Live assist preview capacity is occupied");
  next = previews_.insert(next, std::make_shared<LiveAssistPlane>(device_, release_));
 }
 auto& plane = **next;
 if (bytes > plane.capacity) {
  auto& allocation = plane.storage.handles().allocation;
  gpu::ensure_cuda_ok(allocation.AllocateCandidate([&](void*& p) { return cudaMalloc(&p, bytes); }).failure, "allocate Live assist preview");
  gpu::ensure_cuda_ok(allocation.PromoteCandidate([](void* p) { return cudaFree(p); }).failure, "install Live assist preview");
  plane.rgba = static_cast<std::uint8_t*>(allocation.active());
  plane.capacity = bytes;
 }
 return *next;
}
void LiveDecisionWorker::Evaluate(LiveAnalyzedInput& input, std::shared_ptr<const LivePolicyRead> policy, const ml::runtime::AnalysisCatalog& catalog, std::stop_token stop, LiveViewRequest request) {
 const auto& preview = request.preview;
 const auto& source = *input.source;
 const auto& geometry = source.capture;
 const LiveSpatialBinding binding{geometry.source,geometry.identity,geometry.source_extent,geometry.sampled};
 auto compiled=input.origin->policies->Resolve(policy,catalog,binding);
 auto decision = std::make_shared<LiveFrameDecisions>(LiveFrameDecisions{source.frame,input.generation,compiled});
 decision->request=std::move(policy);
 decision->view = request;
 std::size_t candidate_count{};
 for (const auto& region : input.raw->regions()) candidate_count += region.count;
 decision->candidates.reserve(candidate_count);
 input.preview.reset();
 for (const auto& region : input.raw->regions()) {
  const auto region_id = static_cast<std::uint32_t>(&region-input.raw->regions().data());
  for (std::size_t i=0;i<region.count;++i)
   decision->candidates.push_back({.region=region_id,.candidate=static_cast<std::uint32_t>(i)});
 }
 std::optional<raster::AssistFrame> bound;
 try {
  std::size_t ordinal{};
  struct Group { std::vector<raster::AssistInstance> instances; std::vector<std::size_t> indices; };
  std::map<std::uint16_t,Group> groups;
  for (const auto& region : input.raw->regions()) {
   for (std::size_t i=0;i<region.count;++i) {
    const auto bits = compiled->Class(region.class_references[i]).layers;
    if (bits) {
     auto& group = groups[bits];
     group.instances.push_back(instance(region,i));
     group.indices.push_back(ordinal);
    }
    ++ordinal;
   }
  }
  std::uint16_t preview_bits{};
  if (preview.view != LiveAssistView::Off) {
   std::int32_t ref = -1;
   if (preview.target && catalog.domain==data::catalog::ClassReferenceDomain::Foreground && catalog.catalog) {
    const auto found = catalog.catalog->resolve(preview.target->name.value);
    if (found && LiveCompiledPolicy::Key(*catalog.catalog,*found) == *preview.target) ref = static_cast<std::int32_t>(*found);
   }
   if (preview.target && ref<0) throw std::invalid_argument("Requested Live preview class is unavailable");
   preview_bits = compiled->Class(ref).layers;
   groups.try_emplace(preview_bits);
  }
  if (!groups.empty()) {
   if (!workspace_) workspace_ = std::make_unique<raster::ImageAssistWorkspace>(gpu::DeviceContext(device_,gpu::cuda_image_copy_backend(),gpu::DeviceContextMode::PrimaryInterop,-1,execution_),128U << 20);
   const auto frame = workspace_->Bind({reinterpret_cast<const std::uint8_t*>(source.pixels),source.pitch_bytes,source.pitch_bytes*source.height,
    {source.width,source.height},{0,0,source.width,source.height},raster::AssistPixelFormat::Bgr8,device_,reinterpret_cast<std::uintptr_t>(source.ready),raster::AssistLease::Read<AssistSource>(input.source,release_)});
   bound = frame;
   for (const auto& [bits,group] : groups) {
    raster::AssistPreview show{};
    const bool displaying = preview.view != LiveAssistView::Off && bits == preview_bits;
    std::vector<raster::AssistLayer> layers;
    for (std::size_t n=0;n<compiled->Policy().layers.size();++n) if (bits & (1U<<n)) {
     const auto& layer = compiled->Policy().layers[n];
     auto domain = layer.domain;
     if (domain) { domain->x -= binding.sampled.x; domain->y -= binding.sampled.y; }
     if (displaying && preview.view != LiveAssistView::Combined && layer.id == preview.layer) show.layer = layers.size();
     layers.push_back({&layer.recipe,domain,layer.polarity==imaging::AssistPolarity::Suppress ? -layer.strength : layer.strength,layer.inverted});
    }
    std::vector<float> evidence(group.indices.size());
    std::shared_ptr<LiveAssistPlane> plane;
    raster::ImageAssistWorkspace::Consumer consume;
    auto custody = raster::AssistLease::Allocation(input.annotations);
    if (displaying && (show.layer || preview.view == LiveAssistView::Combined)) {
     show.opacity = preview.opacity;
     show.selection = preview.view == LiveAssistView::Selection;
     show.heatmap = !show.selection;
     const auto bytes = std::size_t(source.width)*source.height*4;
     plane = ReservePreview(bytes);
     custody=raster::AssistLease::Allocation(std::make_shared<std::pair<decltype(plane),decltype(input.annotations)>>(plane,input.annotations));
     consume = [plane, &source, preview](raster::AssistDeviceResult result, std::uintptr_t stream) {
      retain_preview(*plane, source, preview.opacity, result, reinterpret_cast<cudaStream_t>(stream));
     };
    }
    if (!workspace_->Evaluate(frame,layers,group.instances,evidence,show,{std::move(custody)},consume,stop))
     throw std::invalid_argument("Live assist cancelled");
    if (plane) input.preview=std::move(plane);
    for (std::size_t n=0;n<evidence.size();++n) {
     if (!std::isfinite(evidence[n])) throw std::invalid_argument("Live assist returned invalid evidence");
     decision->candidates[group.indices[n]].evidence=evidence[n];
    }
   }
  }
  if (preview.view != LiveAssistView::Off && !input.preview) throw std::invalid_argument("Requested Live preview layer is unavailable");
 } catch (const gpu::ImageStreamExecutionFailure&) { throw; }
  catch (const gpu::CudaContextFailure&) { throw; }
  catch (const gpu::CudaError& error) {
   if (error.shared_failure()) throw;
   if (workspace_) workspace_->Wait();
   decision->assist_failure=error.what();
  } catch (const std::exception& error) {
   // An unproved stream settlement must leave the run's normal physical failure path.
   if (workspace_) workspace_->Wait();
   decision->assist_failure=error.what();
  }
  if (bound) workspace_->ReleaseFrame(*bound);
 if (!decision->assist_failure.empty()) input.preview.reset();
 for (auto& d : decision->candidates) {
  const auto r = d.region, i=d.candidate;
  const auto& region = input.raw->regions()[r];
  auto box = (region.proposals_xyxy.empty() ? region.boxes_xyxy : region.proposals_xyxy)[i];
  for (auto n : {0,2}) { box[n]+=geometry.sampled.x+region.source_region.x; box[n+1]+=geometry.sampled.y+region.source_region.y; }
  d = compiled->Decide(region.class_references[i],box,region.confidences[i],decision->assist_failure.empty()?d.evidence:0.F);
  d.region=r; d.candidate=i;
 }
 decision->preview_applied=static_cast<bool>(input.preview);
 input.decisions=std::move(decision);
}
}  // namespace mmltk::backend::media::live
