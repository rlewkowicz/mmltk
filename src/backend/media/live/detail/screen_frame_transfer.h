#pragma once
#include "src/backend/media/capture/screen_capture_session.h"
#include <cuda_runtime_api.h>
#include "src/frameworks/gpu/cuda/terminal_cuda_retirement_authority.h"
#include <memory>
#include <vector>

namespace mmltk::backend::media::live {
struct ScreenCopyTarget final {
 std::uint8_t* bgr{};
 std::size_t pitch{};
 unsigned width{}, height{};
 cudaStream_t stream{};
};
// One transfer owner per screen source. CUDA operations run in the caller's
// Live command/device scope. Destination readiness follows the supplied stream.
// settle() releases the preceding submission, including its exact source lease.
class ScreenFrameTransfer final {
public:
 ScreenFrameTransfer(int cuda_device, frameworks::gpu::TerminalCudaRetirementAuthority& retirement);
 ~ScreenFrameTransfer();
 ScreenFrameTransfer(const ScreenFrameTransfer&) = delete;
 ScreenFrameTransfer& operator=(const ScreenFrameTransfer&) = delete;
 const std::vector<capture::ScreenDmaFormat>& dma_formats() const;
 // On kUnsupported the settled lease has already requested renegotiation.
 // Operational and settlement failures are terminal.
 capture::Status submit(capture::ScreenFrameLease, capture::CaptureRegion, ScreenCopyTarget);
 capture::Status settle();
private:
 struct Impl;
 frameworks::gpu::TerminalCudaRetirementLease retirement_;
 std::shared_ptr<Impl> impl_;
 capture::Status failure_{};
 void quarantine(capture::Status);
};
}  // namespace mmltk::backend::media::live
