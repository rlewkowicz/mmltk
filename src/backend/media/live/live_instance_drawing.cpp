#include "detail/live_instance_drawing.h"
#include "src/frameworks/gpu/cuda/cuda_error.h"
#include <algorithm>
#include <stdexcept>
import mmltk.backend.imaging.raster;
namespace mmltk::backend::media::live {
namespace raster = imaging::raster;
void LiveInstanceDrawing::Prepare(const LiveAnalyzedInput& input) {
 enabled.clear();
 if (!input.completion || !input.annotations() || !(input.display.boxes || input.display.labels || input.display.masks) || !input.decisions) return;
 const auto& candidates = input.decisions->candidates;
 if (std::ranges::none_of(candidates, [&](const auto& d) { return d.display != (d.raw >= input.display.confidence); })) return;
 if (candidates.size() != input.annotations()->count.value()) throw std::invalid_argument("Live display decisions differ from their candidates");
 enabled.resize(candidates.size());
 std::ranges::transform(candidates, enabled.begin(), [](const auto& d) { return d.display ? 1.F : 0.F; });
 if (enabled.size() <= capacity) return;
 const auto grown = gate.AllocateCandidate([&](void*& ptr) { return cudaMalloc(&ptr, enabled.size() * sizeof(float)); });
 gpu::ensure_cuda_ok(grown.failure, "allocate Live display gates");
 gpu::ensure_cuda_ok(gate.PromoteCandidate(cudaFree).failure, "replace Live display gates");
 capacity = enabled.size();
}
cudaError_t LiveInstanceDrawing::Enqueue(
 const LiveAnalyzedInput& input, CUdeviceptr clean, std::size_t clean_pitch, CUdeviceptr semantic, std::size_t semantic_pitch, cudaStream_t stream) const noexcept {
 const auto& source = *input.source();
 const auto annotations = input.completion ? input.annotations() : nullptr;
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
 if (status == cudaSuccess && annotations) {
  auto regions = std::span{annotations.get(), 1};
  const auto& display = input.display;
  for (const auto& annotation : regions) {
   const auto instance_count = annotation.count.device_view() ? annotation.value_capacity : annotation.count.value();
   if (status != cudaSuccess || instance_count == 0U || !(display.boxes || display.masks || display.labels)) continue;
   const float* confidences = reinterpret_cast<const float*>(annotation.confidences.address);
   float threshold = display.confidence;
   const auto& decisions = input.decisions;
   if (decisions && !enabled.empty()) {
    status = cudaMemcpyAsync(gate.active(), enabled.data(), enabled.size() * sizeof(float), cudaMemcpyHostToDevice, stream);
    if (status != cudaSuccess) break;
    confidences = static_cast<const float*>(gate.active());
    threshold = .5F;
   }
   const raster::InstanceOverlayRgbaWork inference_overlay{
    .overlay = {reinterpret_cast<std::uint8_t*>(semantic), semantic_pitch, static_cast<int>(source.width), static_cast<int>(source.height)},
    .instances =
     {reinterpret_cast<const float*>(annotation.boxes_xyxy.address), reinterpret_cast<const std::uint8_t*>(annotation.colors_rgb.address),
      reinterpret_cast<const int*>(annotation.class_references.address), static_cast<int>(instance_count), annotation.count.device_view()},
    .masks =
     display.masks && annotation.masks_available && annotation.masks.element_type == ml::runtime::AnalysisElementType::Uint8 ? reinterpret_cast<const bool*>(annotation.masks.address) : nullptr,
    .mask_alpha = 115U,
    .box_thickness = display.boxes ? 2 : 0,
    .stream = stream,
    .labels = display.labels,
    .confidences = confidences,
    .confidence_threshold = threshold,
    .mask_logits = {
     display.masks && annotation.masks_available && annotation.masks.element_type != ml::runtime::AnalysisElementType::Uint8 ? reinterpret_cast<const void*>(annotation.masks.address) : nullptr,
     annotation.masks.shape.extents[2], annotation.masks.shape.extents[1], annotation.masks.element_type == ml::runtime::AnalysisElementType::Float16
    }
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
