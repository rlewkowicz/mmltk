#pragma once
#include <ATen/core/ATen_fwd.h>
#include <cuda_runtime.h>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include "backend/data/catalog/class_catalog.h"
#include "frameworks/gpu/cuda/cuda_device_scope.h"

namespace mmltk::backend::models::rfdetr {
/// Provides controlled test access to evaluation sample transfer and device behavior.
namespace testsupport {
/// Identifies the fixture accessor for injecting CUDA operations and inspecting staging storage.
struct EvaluationSampleTestAccess;
}  // namespace testsupport

/// Controls evaluation sample destinations, raster styling and optional pose annotations.
struct RenderSampleOptions final {
  /// Names the output file, selecting JPEG for jpg or jpeg extensions and PNG otherwise.
  std::filesystem::path output_path;
  /// Sets the category palette size, defaulting to six classes.
  int num_classes = 6;
  /// Specifies the box outline width in pixels, converted to an integer for rasterization.
  float box_thickness = 1.0F;
  /// Carries the requested label size, currently unused by the sample raster path.
  int label_size = 12;
  /// Sets mask blending opacity, defaulting to one half.
  float mask_alpha = 0.5F;
  /// Enables joint rendering for samples with keypoint data by default.
  bool keypoints = true;
  /// Requests uncertainty visualization for rendered skeletons, disabled by default.
  bool uncertainty = false;
  /// Retains the admitted class and joint definitions required to project sample skeletons.
  std::shared_ptr<const mmltk::backend::data::catalog::ClassCatalog> class_catalog;
};

/// Draws annotations on a fixed CUDA device and serializes image transfer and encoding through one
/// pending sample.
class EvaluationSampleWriter final {
public:
  /// Defers device selection and draw-stream allocation until the first nonempty sample.
  EvaluationSampleWriter();
  /// Waits for outstanding file work and settles device resources without exposing worker errors to
  /// the caller.
  ~EvaluationSampleWriter();
  /// Prevents copied ownership of the writer’s live stream and file task.
  EvaluationSampleWriter(const EvaluationSampleWriter&) = delete;
  /// Disallows overwriting outstanding sample work through copy assignment.
  EvaluationSampleWriter& operator=(const EvaluationSampleWriter&) = delete;
  /// Ignores empty images and otherwise flushes prior work before drawing on the original CUDA
  /// device and scheduling a file write.
  void Draw(const at::Tensor& image, const at::Tensor& boxes, const at::Tensor& labels,
            const at::Tensor& masks, const RenderSampleOptions& options,
            const at::Tensor* keypoints = nullptr);
  /// Waits for the last scheduled write and propagates asynchronous transfer or encoding errors.
  void Flush();

private:
  friend struct testsupport::EvaluationSampleTestAccess;
  /// Borrows the pending writer’s reusable host tensor for inspection after successful completion.
  const at::Tensor& host_storage() const;
  /// Supplies the stream synchronization operation captured during writer initialization.
  decltype(&cudaStreamSynchronize) synchronize_ = &cudaStreamSynchronize;
  /// Supplies CUDA device operations for stream creation and settlement.
  mmltk::frameworks::gpu::CudaDeviceApi device_api_ =
      mmltk::frameworks::gpu::cuda_runtime_device_api();
  struct Impl;
  /// Owns the lazily initialized transfer state and serial encoding worker.
  std::unique_ptr<Impl> impl_;
};

/// Enqueues RGB palette generation for device labels, requiring valid buffers and a nondefault
/// stream for nonzero counts.
void build_instance_colors_async(const std::int32_t* labels, std::size_t count, int num_classes,
                                 std::uint8_t* colors_rgb, cudaStream_t stream);
}  // namespace mmltk::backend::models::rfdetr
