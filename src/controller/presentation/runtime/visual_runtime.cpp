#include "visual_runtime.h"
#include "common/system/numa_topology.h"
#include "frameworks/gpu/runtime/system_image_runtime.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include <utility>
import mmltk.backend.imaging.raster;

namespace mmltk::controller {
/// GPU runtime types used to build visual producer configurations.
namespace gpu = frameworks::gpu;

std::unique_ptr<gpu::SystemImageRuntime> make_visual_runtime(
    const VisualDeviceSettings& settings, const gpu::DeviceExecution& execution,
    std::shared_ptr<gpu::ImageProductRevisionSequence>&& revisions, std::size_t output_buffer_count,
    std::unique_ptr<gpu::SystemImageModel> model, gpu::DeviceContextMode mode,
    std::optional<gpu::DeviceContext> adopted_context, gpu::ImageProductLayout input_layout,
    gpu::ImageProductLayout output_layout) {
  gpu::SystemImageRuntimeConfig config{
    .device = settings.device,
    .model = std::move(model),
    .context_mode = mode,
    .input_layout = input_layout,
    .output_layout = output_layout,
    .output_buffer_count = output_buffer_count,
    .numa_node = settings.numa_node,
    .execution = execution,
    .product_revisions = std::move(revisions),
    .adopted_context = std::move(adopted_context),
  };
  config.workspace_finalize = [](const auto clean, const auto semantic, const auto destination,
                                 auto& coverage, std::uintptr_t stream) {
    /// Raster operations used to finalize clean and semantic planes into RGBA.
    namespace raster = mmltk::backend::imaging::raster;
    const auto source = [](const auto plane) -> raster::ConstBytes {
      return {reinterpret_cast<const std::uint8_t*>(plane.data), plane.descriptor.pitch_bytes,
              static_cast<int>(plane.descriptor.width), static_cast<int>(plane.descriptor.height)};
    };
    raster::FinalizeRgbaWork work{.clean = source(clean),
                                  .semantic = source(semantic),
                                  .destination = {reinterpret_cast<std::uint8_t*>(destination.data),
                                                  destination.descriptor.pitch_bytes,
                                                  static_cast<int>(destination.descriptor.width),
                                                  static_cast<int>(destination.descriptor.height)},
                                  .full_image = coverage.full_image,
                                  .stream = reinterpret_cast<void*>(stream)};
    const auto submit = [&] {
      mmltk::frameworks::gpu::ensure_cuda_ok(static_cast<cudaError_t>(raster::finalize_rgba(work)),
                                             "workspace raster finalization");
    };
    if (coverage.full_image) {
      submit();
    } else
      for (const auto region : coverage.regions) {
        const raster::IntRect rectangle{region.x1, region.y1, region.x2, region.y2};
        work.regions = {&rectangle, 1U};
        submit();
      }
    coverage.writes_within_extent = true;
  };
  return std::make_unique<mmltk::frameworks::gpu::SystemImageRuntime>(std::move(config));
}

mmltk::frameworks::gpu::DeviceExecution resolve_visual_device_execution(
    const VisualDeviceSettings& settings) {
  return mmltk::frameworks::gpu::resolve_device_execution(
      settings.device, mmltk::common::system::NumaTopology::Capture(), settings.numa_node);
}
}  // namespace mmltk::controller
