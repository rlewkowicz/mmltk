#pragma once
#include "backend/media/live/analysis/live_analysis_product.h"
#include "backend/media/live/live_decision.h"
#include "frameworks/gpu/runtime/system_image_runtime.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include <cuda_runtime_api.h>
#include <memory>
#include <stop_token>

namespace mmltk::backend::media::live {
/// Renders retained decisions on the original GPU, writing directly when the receiver shares its
/// physical context.
class LiveHeldRenderer final {
public:
  /// Defer device resource creation until a retained source is selected.
  LiveHeldRenderer() = default;
  /// Release held drawing state without propagating teardown failures.
  ~LiveHeldRenderer() noexcept;
  /// Release resources and report whether terminal retirement still permits further rendering.
  [[nodiscard]] bool Close() noexcept;
  /// Reevaluate a retained frame into the receiver candidate, rejecting cancellation, unavailable
  /// sources and cross-context direct bindings.
  void Render(frameworks::gpu::SystemImageRuntime&,
              frameworks::gpu::SystemImageRuntime::OutputCandidate&, const LiveAnalysisProduct&,
              LiveAnalysisProduct&, std::shared_ptr<const LivePolicyRead>, LiveViewRequest,
              LiveDisplaySettings, std::stop_token);

private:
  struct Resources;
  /// Destroy drawing resources on the original device and retain their context through restoration.
  void Release() noexcept;
  /// Record device failure and transfer unresolved rendering resources into terminal custody.
  void Quarantine(cudaError_t) noexcept;
  /// Caches device-specific drawing state until closure or an origin change.
  std::shared_ptr<Resources> resources_;
  /// Reserves ownership for a failed submission, settlement or context restoration.
  frameworks::gpu::ReservedCudaRetirement retirement_;
};
}  // namespace mmltk::backend::media::live
