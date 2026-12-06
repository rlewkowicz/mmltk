#pragma once
#include "live_analysis_product.h"
#include "live_decision.h"
#include "src/frameworks/gpu/image/image_buffer.h"
#include "src/frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include <stop_token>
namespace mmltk::backend::media::live {
// The receiver worker draws on the selected source's original device. The
// resulting paired planes use the ordinary same-device, peer or staged copy.
class LiveHeldRenderer final {
public:
 LiveHeldRenderer() = default;
 ~LiveHeldRenderer() noexcept;
 [[nodiscard]] bool Close() noexcept;
 [[nodiscard]] frameworks::gpu::BorrowedImageProductReadView Render(
  const LiveAnalysisProduct&, LiveAnalysisProduct&, std::shared_ptr<const LivePolicyRead>, LiveViewRequest, LiveDisplaySettings, std::stop_token);

private:
 struct Resources;
 void Release() noexcept;
 void Quarantine(cudaError_t) noexcept;
 std::shared_ptr<Resources> resources_;
 frameworks::gpu::TerminalCudaRetirementOwner retirement_{1};
 frameworks::gpu::TerminalCudaRetirementLease custody_ = frameworks::gpu::ReserveTerminalCudaLease(retirement_);
};
}  // namespace mmltk::backend::media::live
