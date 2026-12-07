#include "detail/live_instance_drawing.h"
#include "src/frameworks/gpu/cuda/cuda_error.h"
#include <algorithm>
#include <stdexcept>
import mmltk.backend.imaging.raster;
namespace mmltk::backend::media::live {
namespace raster = imaging::raster;
namespace {
bool draws_instances(const LiveAnalyzedInput& input) noexcept {
 return input.completion && input.annotations() && (input.display.boxes || input.display.labels || (input.display.masks && input.annotations()->masks_available));
}
}  // namespace
void LiveInstanceDrawing::Prepare(const LiveAnalyzedInput& input) {
 if (!draws_instances(input) || input.annotations()->count.pending() || !input.decisions) {
  visible_.reset();
  source_.reset();
  decisions_.reset();
  return;
 }
 const bool same_source = !source_.owner_before(input.completion) && !input.completion.owner_before(source_);
 if (same_source && !decisions_.owner_before(input.decisions) && !input.decisions.owner_before(decisions_)) return;
 const auto& candidates = input.decisions->candidates;
 if (candidates.size() != input.annotations()->count.value()) throw std::invalid_argument("Live display decisions differ from their candidates");
 const auto visible = static_cast<std::size_t>(std::ranges::count(candidates, true, &LiveDecision::display));
 if (visible && visible < candidates.size()) {
  const auto bytes = visible * sizeof(std::uint32_t);
  if (!staging_) staging_ = gpu::PinnedHostBuffer::ForCurrentDevice();
  const bool growing = bytes > staging_->capacity_bytes() || bytes > capacity_;
  if (growing) source_.reset();
  if (!staging_->try_ensure_settled_bytes(bytes)) throw std::bad_alloc{};
  if (bytes > capacity_) {
   const auto grown = indices_.AllocateCandidate([bytes](void*& ptr) { return cudaMalloc(&ptr, bytes); });
   gpu::ensure_cuda_ok(grown.failure, "allocate Live display indices");
   gpu::ensure_cuda_ok(indices_.PromoteCandidate(cudaFree).failure, "replace Live display indices");
   capacity_ = bytes;
  }
  auto* indices = static_cast<std::uint32_t*>(staging_->data());
  bool changed = growing || !same_source || visible_ != visible || upload_;
  std::size_t next{};
  for (std::size_t i = 0; i < candidates.size(); ++i) {
   if (!candidates[i].display) continue;
   changed = changed || indices[next] != i;
   indices[next++] = static_cast<std::uint32_t>(i);
  }
  upload_ = changed;
 } else upload_ = false;
 source_ = input.completion;
 decisions_ = input.decisions;
 visible_ = visible;
}
cudaError_t LiveInstanceDrawing::Release() noexcept {
 const auto device = indices_.ReleaseAll(cudaFree).failure;
 const auto host = staging_ ? staging_->ReleaseSettled() : CUDA_SUCCESS;
 return device == cudaSuccess ? static_cast<cudaError_t>(host) : device;
}
cudaError_t LiveInstanceDrawing::Enqueue(
 const LiveAnalyzedInput& input, CUdeviceptr clean, std::size_t clean_pitch, CUdeviceptr semantic, std::size_t semantic_pitch, cudaStream_t stream) noexcept {
 const auto& source = *input.source();
 cudaError_t status = cudaStreamWaitEvent(stream, source.ready, 0U);
 if (status == cudaSuccess) {
  const raster::CopyBgrToRgbaWork copy{
   .source_bgr = {reinterpret_cast<const std::uint8_t*>(source.pixels), source.pitch_bytes, static_cast<int>(source.width), static_cast<int>(source.height)},
   .target_rgba = raster::pitched_rgba_target(reinterpret_cast<std::uint8_t*>(clean), clean_pitch, static_cast<int>(source.width), static_cast<int>(source.height)),
   .stream = stream
  };
  status = static_cast<cudaError_t>(raster::copy_bgr_to_rgba(copy));
 }
 if (status == cudaSuccess) status = cudaMemset2DAsync(reinterpret_cast<void*>(semantic), semantic_pitch, 0, static_cast<std::size_t>(source.width) * 4U, source.height, stream);
 if (status == cudaSuccess && draws_instances(input)) {
  const auto& annotation = *input.annotations();
  const auto& display = input.display;
  const auto instance_count = visible_ || !annotation.count.device_view() ? annotation.count.value() : annotation.value_capacity;
  if (visible_.value_or(instance_count)) {
   const bool sparse = visible_ && *visible_ < instance_count;
   if (sparse && upload_) {
    status = cudaMemcpyAsync(indices_.active(), staging_->data(), *visible_ * sizeof(std::uint32_t), cudaMemcpyHostToDevice, stream);
    if (status != cudaSuccess) return status;
    upload_ = false;
   }
   const raster::InstanceOverlayRgbaWork inference_overlay{
    .overlay = {reinterpret_cast<std::uint8_t*>(semantic), semantic_pitch, static_cast<int>(source.width), static_cast<int>(source.height)},
    .instances =
     {reinterpret_cast<const float*>(annotation.boxes_xyxy.address), reinterpret_cast<const std::uint8_t*>(annotation.colors_rgb.address),
      reinterpret_cast<const int*>(annotation.class_references.address), static_cast<int>(instance_count), visible_ ? nullptr : annotation.count.device_view()},
    .masks =
     display.masks && annotation.masks_available && annotation.masks.element_type == ml::runtime::AnalysisElementType::Uint8 ? reinterpret_cast<const bool*>(annotation.masks.address) : nullptr,
    .mask_alpha = 115U,
    .box_thickness = display.boxes ? 2 : 0,
    .stream = stream,
    .labels = display.labels,
    .confidences = visible_ ? nullptr : reinterpret_cast<const float*>(annotation.confidences.address),
    .confidence_threshold = display.confidence,
    .mask_logits = {
     display.masks && annotation.masks_available && annotation.masks.element_type != ml::runtime::AnalysisElementType::Uint8 ? reinterpret_cast<const void*>(annotation.masks.address) : nullptr,
     annotation.masks.shape.extents[2], annotation.masks.shape.extents[1], annotation.masks.element_type == ml::runtime::AnalysisElementType::Float16
    },
    .indices = sparse ? static_cast<const std::uint32_t*>(indices_.active()) : nullptr,
    .index_count = sparse ? static_cast<int>(*visible_) : 0
   };
   status = static_cast<cudaError_t>(raster::raster_instance_overlay_rgba(inference_overlay));
  }
 }
 if (status == cudaSuccess && input.preview) {
  status = static_cast<cudaError_t>(raster::composite_rgba(
   {raster::pitched_rgba_target(reinterpret_cast<std::uint8_t*>(semantic), semantic_pitch, int(source.width), int(source.height)),
    {input.preview->rgba, source.width * 4ULL, int(source.width), int(source.height)}, stream, true}));
 }
 if (input.decisions) {
  for (const auto r : input.decisions->policy->Clip()) {
   if (status != cudaSuccess) break;
   status = cudaMemset2DAsync(reinterpret_cast<void*>(semantic + r.y * semantic_pitch + r.x * 4ULL), semantic_pitch, 0, r.width * 4ULL, r.height, stream);
  }
 }
 return status;
}
cudaError_t LiveInstanceDrawing::DrawManual(const DeviceFrameView& source, const OverlayView& manual_overlay, CUdeviceptr semantic, std::size_t pitch, cudaStream_t stream) noexcept {
 cudaError_t status = cudaSuccess;
 if (manual_overlay.has_content) {
  const std::uint64_t right = static_cast<std::uint64_t>(source.region.x) + source.width;
  const std::uint64_t bottom = static_cast<std::uint64_t>(source.region.y) + source.height;
  if (right > manual_overlay.width || bottom > manual_overlay.height) {
   status = cudaErrorInvalidValue;
  } else {
   status = cudaStreamWaitEvent(stream, manual_overlay.ready, 0U);
  }
  if (status == cudaSuccess) {
   const CUdeviceptr manual_region = manual_overlay.rgba + static_cast<std::size_t>(source.region.y) * manual_overlay.pitch_bytes + static_cast<std::size_t>(source.region.x) * 4U;
   const raster::CompositeRgbaWork composite{
    .base_rgba = raster::pitched_rgba_target(reinterpret_cast<std::uint8_t*>(semantic), pitch, static_cast<int>(source.width), static_cast<int>(source.height)),
    .overlay_rgba = {reinterpret_cast<const std::uint8_t*>(manual_region), manual_overlay.pitch_bytes, static_cast<int>(source.width), static_cast<int>(source.height)},
    .stream = stream,
    .preserve_alpha = true
   };
   status = static_cast<cudaError_t>(raster::composite_rgba(composite));
  }
 }
 return status;
}
}  // namespace mmltk::backend::media::live
