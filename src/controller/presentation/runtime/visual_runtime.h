#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include "controller/presentation/visual/visual_source_reader.h"
#include "frameworks/gpu/cuda/device_execution.h"
#include "frameworks/gpu/image/image_buffer.h"
#include "frameworks/gpu/image/image_types.h"
#include "frameworks/gpu/image/image_workspace.h"
#include "frameworks/gpu/runtime/system_image_model.h"
#include "frameworks/reflection/reflected_field_policy.h"

namespace mmltk::frameworks::gpu {
class SystemImageRuntime;
class ImageProductRevisionSequence;
}  // namespace mmltk::frameworks::gpu

namespace mmltk::controller {
namespace detail {
class VisualRuntimeOwner;
}

/// Device placement and pixel bounds for visual runtime creation.
struct VisualDeviceSettings final {
  /// Nonnegative CUDA ordinal selected for execution.
  int device = -1;
  /// Maximum supported horizontal pixel extent.
  std::uint32_t maximum_width = 0U;
  /// Maximum supported number of pixel rows.
  std::uint32_t maximum_height = 0U;
  /// Requested NUMA node or minus one for automatic placement.
  int numa_node = -1;

  /// Require a device, positive extents and an optional nonnegative NUMA choice.
  [[nodiscard]] constexpr bool valid() const noexcept {
    return device >= 0 && numa_node >= -1 && maximum_width != 0U && maximum_height != 0U;
  }
};

/// Build an owned image runtime using the supplied shared revision sequence.
using VisualRuntimeFactory =
    std::function<std::unique_ptr<mmltk::frameworks::gpu::SystemImageRuntime>(
        std::shared_ptr<mmltk::frameworks::gpu::ImageProductRevisionSequence>)>;

/// Stateless producer interface relying on the bound worker for lifetime and synchronization.
template <class Producer>
class VisualWorkspaceProducer {
public:
  /// Try to borrow the worker’s selected workspace without waiting for its lock.
  [[nodiscard]] frameworks::gpu::BorrowedImageWorkspace BorrowWorkspace() const;
  /// Read the worker’s current workspace and product identity.
  [[nodiscard]] frameworks::gpu::ImageWorkspaceObservation ObserveWorkspace() const;
  /// Transfer display preparation demand to the producer’s worker.
  void RequestWorkspace(VisualWorkspaceRequest);
  /// Check whether the associated worker has completed shutdown.
  [[nodiscard]] bool stopped() const noexcept;

private:
  friend Producer;
  /// Restrict binding to the producer that supplies the worker.
  VisualWorkspaceProducer() = default;
  /// End the stateless interface within its producer’s lifetime.
  ~VisualWorkspaceProducer() = default;
};

/// Build a GPU runtime owning the model and revision sequence with stream-ordered RGBA
/// finalization.
[[nodiscard]] std::unique_ptr<frameworks::gpu::SystemImageRuntime> make_visual_runtime(
    const VisualDeviceSettings&, const frameworks::gpu::DeviceExecution&,
    std::shared_ptr<frameworks::gpu::ImageProductRevisionSequence>&&,
    std::size_t output_buffer_count, std::unique_ptr<frameworks::gpu::SystemImageModel>,
    frameworks::gpu::DeviceContextMode,
    std::optional<frameworks::gpu::DeviceContext> adopted_context = {},
    frameworks::gpu::ImageProductLayout input_layout = frameworks::gpu::ImageProductLayout::Clean,
    frameworks::gpu::ImageProductLayout output_layout =
        frameworks::gpu::ImageProductLayout::CleanAndSemantic);
/// Resolve execution placement from the selected device and captured NUMA topology.
[[nodiscard]] mmltk::frameworks::gpu::DeviceExecution resolve_visual_device_execution(
    const VisualDeviceSettings&);
MMLTK_REFLECT_FIELDS(VisualDeviceSettings)
}  // namespace mmltk::controller
