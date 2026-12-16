#include "src/controller/subsystems/live/live_receiver_copy.h"
#include <new>
#include "src/backend/media/live/live_measurement.h"
#include "src/frameworks/gpu/image/image_source_binding.h"
#include "src/frameworks/gpu/image/image_types.h"
#include <utility>
namespace mmltk::controller::detail {
namespace {
cudaError_t Wait(const std::uintptr_t stream, const std::uintptr_t event) noexcept { return cudaStreamWaitEvent(reinterpret_cast<cudaStream_t>(stream), reinterpret_cast<cudaEvent_t>(event), 0U); }
cudaError_t Copy(const mmltk::frameworks::gpu::ImagePlaneView target, const std::uintptr_t source, const std::size_t source_pitch, const std::uintptr_t stream) noexcept {
 const auto submitted = cudaMemcpy2DAsync(reinterpret_cast<void*>(target.data), target.descriptor.pitch_bytes, reinterpret_cast<const void*>(source), source_pitch, target.descriptor.row_bytes(),
  target.descriptor.height, cudaMemcpyDeviceToDevice, reinterpret_cast<cudaStream_t>(stream));
 if (submitted == cudaSuccess) {
  if (auto* window = backend::media::live::performance::LiveMeasurement::active()) {
   using backend::media::live::performance::CopyMetric;
   const auto metric = target.descriptor.kind == frameworks::gpu::ImagePlaneKind::Clean ? CopyMetric::receiver_clean : CopyMetric::receiver_semantic;
   window->copies[metric].add(target.descriptor.row_bytes(), target.descriptor.height);
  }
 }
 return submitted;
}
}  // namespace
LiveReceiverCopyOperations native_live_receiver_copy_operations() noexcept {
 return {
  .wait = &Wait,
  .copy = &Copy,
 };
}
cudaError_t copy_live_receiver_frame(const mmltk::frameworks::gpu::ImagePlaneView clean, const mmltk::frameworks::gpu::ImagePlaneView semantic,
 mmltk::backend::media::live::LiveCompositeOutputLease const& lease, mmltk::backend::media::live::LiveAnalysisProduct& analysis, const std::uintptr_t stream,
 const LiveReceiverCopyOperations& operations, const bool semantic_already_transparent) noexcept {
 if (!clean.valid() || !semantic.valid() || clean.data == semantic.data || !lease || stream == 0U || !operations.valid()) return cudaErrorInvalidValue;
 const auto& source = lease.view();
 const bool retained = source.binding.typed();
 frameworks::gpu::ImagePlaneView bound{};
 if (retained &&
     (!source.binding.valid(&bound) || (source.binding.transparent && !source.semantic_transparent) || clean.descriptor != bound.descriptor ||
      semantic.descriptor != source.binding.semantic.descriptor || clean.data != source.clean || semantic.data != source.semantic || clean.descriptor.pitch_bytes != source.clean_pitch_bytes ||
      semantic.descriptor.pitch_bytes != source.semantic_pitch_bytes || semantic.allocation.identity != source.binding.semantic.allocation.identity ||
      clean.allocation.identity != bound.allocation.identity || clean.data != bound.data || semantic.data != source.binding.semantic.data))
  return cudaErrorInvalidValue;
 if (clean.descriptor.kind != mmltk::frameworks::gpu::ImagePlaneKind::Clean || semantic.descriptor.kind != mmltk::frameworks::gpu::ImagePlaneKind::Semantic ||
     clean.descriptor.format != (retained ? bound.descriptor.format : frameworks::gpu::ImageFormat::Rgba8) || semantic.descriptor.format != mmltk::frameworks::gpu::ImageFormat::Rgba8 ||
     source.width != clean.descriptor.width || source.height != clean.descriptor.height || source.width != semantic.descriptor.width || source.height != semantic.descriptor.height ||
     source.ready_event != lease.frame_revision().ready_event || source.clean_pitch_bytes < clean.descriptor.row_bytes() || source.semantic_pitch_bytes < semantic.descriptor.row_bytes() ||
     !source.matches_analysis(lease.frame_revision().frame))
  return cudaErrorInvalidValue;
 cudaError_t status = operations.wait(stream, source.ready_event);
 if (!retained && status == cudaSuccess) status = operations.copy(clean, source.clean, source.clean_pitch_bytes, stream);
 if (!retained && status == cudaSuccess && !(source.semantic_transparent && semantic_already_transparent)) status = operations.copy(semantic, source.semantic, source.semantic_pitch_bytes, stream);
 if (status == cudaSuccess) {
  try {
   if (source.capture.preview)
    analysis.Reset();
   else if (source.analysis)
    analysis.CopyFrom(*source.analysis);
   else
    analysis.Reset(lease.frame_revision().frame);
  } catch (const std::bad_alloc&) { status = cudaErrorMemoryAllocation; } catch (...) {
   status = cudaErrorInvalidValue;
  }
 }
 return status;
}
}  // namespace mmltk::controller::detail
