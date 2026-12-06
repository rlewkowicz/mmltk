#include "detail/live_decision_worker.h"
#include "src/frameworks/gpu/cuda/cuda_error.h"
#include "src/frameworks/gpu/cuda/cuda_context_scope.h"
#include <algorithm>
#include <array>
#include <span>
#include <ranges>
#include <stdexcept>
#include <cmath>
import mmltk.backend.imaging.raster;
namespace mmltk::backend::media::live {
namespace raster = imaging::raster;
namespace {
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
struct PreviewGroup {
 std::uint16_t bits{};
 raster::AssistPreview show;
};
PreviewGroup resolve_preview(const LiveAssistPreview& preview, const LiveCompiledPolicy& policy) {
 std::int32_t reference = -1;
 if (preview.target) {
  const auto& catalog = policy.catalog;
  if (catalog.domain == data::catalog::ClassReferenceDomain::Foreground && catalog.catalog) {
   const auto found = catalog.catalog->resolve(preview.target->name.value);
   if (found && LiveCompiledPolicy::Key(*catalog.catalog, *found) == *preview.target) reference = static_cast<std::int32_t>(*found);
  }
  if (reference < 0) throw std::invalid_argument("Requested Live preview class is unavailable");
 }
 PreviewGroup group{policy.Class(reference).layers, {.opacity = preview.opacity, .heatmap = preview.view != LiveAssistView::Selection, .selection = preview.view == LiveAssistView::Selection}};
 if (preview.view != LiveAssistView::Combined) {
  std::size_t index{};
  const auto& layers = policy.Policy().layers;
  for (std::size_t i = 0; i < layers.size(); ++i) {
   if (!(group.bits & (1U << i))) continue;
   if (layers[i].id == preview.layer) { group.show.layer = index; break; }
   ++index;
  }
  if (!group.show.layer) throw std::invalid_argument("Requested Live preview layer is unavailable");
 }
 return group;
}
// Reuse after a refusal requires a settled stream. A failure proving settlement
// escapes this handler, as do physical execution and context failures.
bool try_assist(const std::unique_ptr<raster::ImageAssistWorkspace>& workspace, std::string& refusal, auto&& operation) {
 try {
  operation();
  return true;
 } catch (const gpu::ImageStreamExecutionFailure&) { throw; }
 catch (const gpu::CudaContextFailure&) { throw; }
 catch (const gpu::CudaError& error) {
  if (error.shared_failure()) throw;
  if (refusal.empty()) refusal = error.what();
 } catch (const std::exception& error) {
  if (refusal.empty()) refusal = error.what();
 }
 if (workspace) workspace->Wait();
 return false;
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
void LiveDecisionWorker::Evaluate(LiveAnalyzedInput& input, std::shared_ptr<const LivePolicyRead> policy, std::stop_token stop, LiveViewRequest request) {
 const auto& preview = request.preview;
 const auto& catalog = input.completion->catalog();
 const auto regions = input.completion->candidates()->regions();
 const auto& source = *input.source();
 const auto& geometry = source.capture;
 const LiveSpatialBinding binding{geometry.source,geometry.identity,geometry.source_extent,geometry.sampled};
 auto compiled=input.origin()->policies->Resolve(policy,catalog,binding);
 auto decision = std::make_shared<LiveFrameDecisions>(LiveFrameDecisions{source.frame,input.generation(),compiled});
 decision->request=std::move(policy);
 decision->view = request;
 std::size_t candidate_count{};
 for (const auto& region : regions) candidate_count += region.count;
 decision->candidates.reserve(candidate_count);
 input.preview.reset();
 for (const auto& region : regions) {
  const auto region_id = static_cast<std::uint32_t>(&region-regions.data());
  for (std::size_t i=0;i<region.count;++i)
   decision->candidates.push_back({.region=region_id,.candidate=static_cast<std::uint32_t>(i)});
 }
 std::string preview_failure;
 std::optional<PreviewGroup> preview_group;
 if (preview.view != LiveAssistView::Off)
  try_assist(workspace_, preview_failure, [&] { preview_group = resolve_preview(preview, *compiled); });
 grouped_.clear();
 std::optional<raster::AssistFrame> frame;
 try_assist(workspace_, decision->assist_failure, [&] {
  bool ordered = true;
  for (std::size_t ordinal = 0; ordinal < decision->candidates.size(); ++ordinal) {
   const auto& d = decision->candidates[ordinal];
   const auto bits = compiled->Class(regions[d.region].class_references[d.candidate]).layers;
   if (!bits) continue;
   if (grouped_.empty()) grouped_.reserve(candidate_count);
   else if (grouped_.back().layers > bits) ordered = false;
   grouped_.push_back({ordinal, bits});
  }
  if (!ordered) std::ranges::sort(grouped_, {}, &GroupedCandidate::layers);
  if (!grouped_.empty() || preview_group) {
   if (!workspace_) workspace_ = std::make_unique<raster::ImageAssistWorkspace>(gpu::DeviceContext(device_,gpu::cuda_image_copy_backend(),gpu::DeviceContextMode::PrimaryInterop,-1,execution_),128U << 20);
   frame = workspace_->Bind(input.completion->image());
  }
 });

 if (frame) {
  const auto evaluate_group = [&](std::uint16_t bits, std::span<const GroupedCandidate> group) {
   if (stop.stop_requested()) return;
   std::array<raster::AssistLayer, kLiveLayerCapacity> storage;
   std::size_t layer_count{};
   for (std::size_t n = 0; n < compiled->Policy().layers.size(); ++n) {
    if (!(bits & (1U << n))) continue;
    const auto& layer = compiled->Policy().layers[n];
    auto domain = layer.domain;
    if (domain) { domain->x -= binding.sampled.x; domain->y -= binding.sampled.y; }
    storage[layer_count++] = {&layer.recipe, domain, layer.polarity == imaging::AssistPolarity::Suppress ? -layer.strength : layer.strength, layer.inverted};
   }
   const auto layers = std::span{storage}.first(layer_count);
   const bool displaying = preview_group && bits == preview_group->bits;
   if (!try_assist(workspace_, displaying ? preview_failure : decision->assist_failure, [&] {
    instances_.clear();
    instances_.reserve(group.size());
    evidence_.resize(group.size());
    for (const auto& member : group) {
     const auto& d = decision->candidates[member.ordinal];
     instances_.push_back(instance(regions[d.region], d.candidate));
    }
   })) return;

   const auto submit = [&](raster::AssistPreview show, raster::AssistLease custody, const raster::ImageAssistWorkspace::Consumer& consume = {}) {
    if (!workspace_->Evaluate(*frame, layers, instances_, evidence_, show, {std::move(custody)}, consume, stop))
     throw std::invalid_argument("Live assist cancelled");
   };
   bool delivered = false;
   if (displaying) {
    delivered = try_assist(workspace_, preview_failure, [&] {
     auto plane = ReservePreview(std::size_t{source.width} * source.height * 4);
     auto resources = std::pair{plane, input.annotations()};
     auto custody = raster::AssistLease::Allocation(std::make_shared<decltype(resources)>(std::move(resources)));
     submit(preview_group->show, std::move(custody), [plane, &source, opacity = preview.opacity](raster::AssistDeviceResult result, std::uintptr_t stream) {
      retain_preview(*plane, source, opacity, result, reinterpret_cast<cudaStream_t>(stream));
     });
     input.preview = std::move(plane);
    });
   }
   if (!delivered && !group.empty() && !stop.stop_requested())
    delivered = try_assist(workspace_, decision->assist_failure, [&] { submit({}, raster::AssistLease::Allocation(input.annotations())); });

   if (delivered) {
    for (std::size_t n = 0; n < group.size(); ++n) {
     auto& d = decision->candidates[group[n].ordinal];
     d.evidence = evidence_[n];
     d.evidence_available = std::isfinite(d.evidence);
     if (!d.evidence_available && decision->assist_failure.empty()) decision->assist_failure = "Live assist returned invalid evidence";
    }
   }
  };
  bool preview_group_seen = false;
  for (auto group : grouped_ | std::views::chunk_by([](const auto& a, const auto& b) { return a.layers == b.layers; })) {
   const auto bits = group.front().layers;
   evaluate_group(bits, group);
   preview_group_seen |= preview_group && preview_group->bits == bits;
  }
  if (preview_group && !preview_group_seen) evaluate_group(preview_group->bits, {});
  workspace_->ReleaseFrame(*frame);
 }
 if (!preview_failure.empty()) decision->assist_failure = std::move(preview_failure);
 const bool cancelled = frame && stop.stop_requested();
 if (cancelled) {
  input.preview.reset();
  decision->assist_failure = "Live assist cancelled";
 }
 for (auto& d : decision->candidates) {
  const auto r = d.region, i=d.candidate;
  const auto& region = regions[r];
  auto box = (region.proposals_xyxy.empty() ? region.boxes_xyxy : region.proposals_xyxy)[i];
  for (auto n : {0,2}) { box[n]+=geometry.sampled.x+region.source_region.x; box[n+1]+=geometry.sampled.y+region.source_region.y; }
  d = compiled->Decide(region.class_references[i],box,region.confidences[i],d.evidence_available && !cancelled ? std::optional{d.evidence} : std::nullopt);
  d.region=r; d.candidate=i;
 }
 decision->preview_applied=static_cast<bool>(input.preview);
 input.decisions=std::move(decision);
}
}  // namespace mmltk::backend::media::live
