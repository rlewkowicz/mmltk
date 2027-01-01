#pragma once
#include <exception>
#include <memory>

namespace mmltk::frameworks::gpu {
class DeviceContext;
class ImageStream;

/// Optional algorithm owner participating in runtime context binding and ordered shutdown.
class SystemImageModel {
public:
  /// Report physical release separately from any error encountered during cleanup.
  struct Release final {
    /// True only when model resources no longer require retention.
    bool all_released = true;
    /// Optional exception preserved even when destruction is safe.
    std::exception_ptr failure{};
  };

  /// Destroy the model after the runtime has secured resource release.
  virtual ~SystemImageModel() = default;

  /// Receive the runtime's exact execution context and shared submission stream.
  virtual void BindExecutionContext(const DeviceContext&, std::shared_ptr<ImageStream>) {}

  /// Stop new model work before runtime settlement starts.
  virtual void StopIngress() noexcept {}

  /// Report remaining physical ownership without throwing, defaulting to fully released.
  [[nodiscard]] virtual Release ReleaseResources() noexcept { return {}; }
};
}  // namespace mmltk::frameworks::gpu
