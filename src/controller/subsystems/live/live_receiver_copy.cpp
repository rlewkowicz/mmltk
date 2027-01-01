#include "live_receiver_copy.h"
#include <new>
#include "backend/media/live/timing/live_measurement.h"
#include "frameworks/gpu/image/image_source_binding.h"
#include "frameworks/gpu/image/image_types.h"
#include <utility>

namespace mmltk::controller::detail {
namespace {
/// Orders subsequent stream operations after the producer event and returns CUDA status.
cudaError_t Wait(const std::uintptr_t stream, const std::uintptr_t event) noexcept {
  return cudaStreamWaitEvent(reinterpret_cast<cudaStream_t>(stream),
                             reinterpret_cast<cudaEvent_t>(event), 0U);
}

/// Queues a pitched device copy and accounts for successfully submitted pixel bytes.
cudaError_t Copy(const mmltk::frameworks::gpu::ImagePlaneView target, const std::uintptr_t source,
                 const std::size_t source_pitch, const std::uintptr_t stream) noexcept {
  const auto submitted = cudaMemcpy2DAsync(
      reinterpret_cast<void*>(target.data), target.descriptor.pitch_bytes,
      reinterpret_cast<const void*>(source), source_pitch, target.descriptor.row_bytes(),
      target.descriptor.height, cudaMemcpyDeviceToDevice, reinterpret_cast<cudaStream_t>(stream));
  if (submitted == cudaSuccess) {
    if (auto* window = backend::media::live::performance::LiveMeasurement::active()) {
      /// Separates clean image transfer measurements from semantic transfer measurements.
      using backend::media::live::performance::CopyMetric;
      const auto metric = target.descriptor.kind == frameworks::gpu::ImagePlaneKind::Clean
                              ? CopyMetric::receiver_clean
                              : CopyMetric::receiver_semantic;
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

cudaError_t copy_live_receiver_frame(
    const mmltk::frameworks::gpu::ImagePlaneView clean,
    const mmltk::frameworks::gpu::ImagePlaneView semantic,
    mmltk::backend::media::live::LiveCompositeOutputLease const& lease,
    mmltk::backend::media::live::LiveAnalysisProduct& analysis, const std::uintptr_t stream,
    const LiveReceiverCopyOperations& operations,
    const bool semantic_already_transparent) noexcept {
  if (!clean.valid() || !semantic.valid() || clean.data == semantic.data || !lease ||
      stream == 0U || !operations.valid())
    return cudaErrorInvalidValue;
  const auto& source = lease.view();
  const bool retained = source.binding.typed();
  frameworks::gpu::ImagePlaneView bound{};
  if (retained && (!source.binding.valid(&bound) ||
                   (source.binding.transparent && !source.semantic_transparent)))
    return cudaErrorInvalidValue;
  const auto matches_plane = [&](const frameworks::gpu::ImagePlaneView& target,
                                 const frameworks::gpu::ImagePlaneView& binding,
                                 std::uintptr_t address, std::size_t pitch) {
    return live_receiver_extent_matches(source, target) && pitch >= target.descriptor.row_bytes() &&
           (!retained || (target.descriptor == binding.descriptor &&
                          target.allocation.identity == binding.allocation.identity &&
                          target.data == binding.data && target.data == address &&
                          target.descriptor.pitch_bytes == pitch));
  };
  if (clean.descriptor.kind != mmltk::frameworks::gpu::ImagePlaneKind::Clean ||
      semantic.descriptor.kind != mmltk::frameworks::gpu::ImagePlaneKind::Semantic ||
      clean.descriptor.format !=
          (retained ? bound.descriptor.format : frameworks::gpu::ImageFormat::Rgba8) ||
      semantic.descriptor.format != mmltk::frameworks::gpu::ImageFormat::Rgba8 ||
      !matches_plane(clean, bound, source.clean, source.clean_pitch_bytes) ||
      !matches_plane(semantic, source.binding.semantic, source.semantic,
                     source.semantic_pitch_bytes) ||
      source.ready_event != lease.frame_revision().ready_event ||
      !source.matches_analysis(lease.frame_revision().frame))
    return cudaErrorInvalidValue;
  cudaError_t status = operations.wait(stream, source.ready_event);
  if (!retained && status == cudaSuccess)
    status = operations.copy(clean, source.clean, source.clean_pitch_bytes, stream);
  if (!retained && status == cudaSuccess &&
      !(source.semantic_transparent && semantic_already_transparent))
    status = operations.copy(semantic, source.semantic, source.semantic_pitch_bytes, stream);
  if (status == cudaSuccess) {
    try {
      if (source.capture.preview)
        analysis.Reset();
      else if (source.analysis)
        analysis.CopyFrom(*source.analysis);
      else
        analysis.Reset(lease.frame_revision().frame);
    } catch (const std::bad_alloc&) {
      status = cudaErrorMemoryAllocation;
    } catch (...) {
      status = cudaErrorInvalidValue;
    }
  }
  return status;
}
}  // namespace mmltk::controller::detail
