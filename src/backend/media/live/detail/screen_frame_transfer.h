#pragma once
#include "src/backend/media/capture/status.h"
#include "src/backend/media/capture/capture_transport.h"
#include "src/backend/imaging/visual_geometry.h"
#include "src/backend/media/capture/screen_capture_session.h"
#include <cuda_runtime_api.h>
#include "src/frameworks/gpu/cuda/terminal_cuda_retirement_authority.h"
#include "src/frameworks/gpu/image/image_geometry.h"
#include "src/frameworks/gpu/memory/device_dma_pool.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <stop_token>
#include <vector>
namespace mmltk::frameworks::gpu {
class DeviceDmaPool;
}
namespace mmltk::backend::media::live {
class LiveCudaReleaseStatus;
struct ScreenTransferTiming final {
 bool direct_pool{};
 std::uint64_t import_begin{}, image_begin{}, image_created{}, image_bound{}, imported{}, drawn{}, mapped{}, arrayed{}, copied{}, unmapped{};
 std::uint64_t restored{}, joined{}, recorded{};
 std::uint64_t settling{}, settled{};
 // CUDA stream durations in milliseconds. Direct pool writes use only the
 // sample interval, including GL/CUDA ordering. Absent stages stay negative.
 std::array<float, 3> cuda_ms{-1, -1, -1};
};
struct ScreenCopyTarget final {
 // Alias the slot allocation's immutable view once. Its control block owns
 // device-wide virtual memory and this stream, independently of the slot/session.
 struct Allocation final {
  std::uint8_t* const bgr;
  const std::size_t pitch;
  const unsigned width, height;
  const cudaStream_t stream;
  const cudaEvent_t ready;
 };
 std::shared_ptr<const Allocation> allocation;
 unsigned width{}, height{};
 std::uint8_t* direct{};
 frameworks::gpu::SourceChannels order = frameworks::gpu::SourceChannels::Bgr;
 const frameworks::gpu::DeviceDmaPool::Lease* writer{};
};
enum class ScreenDisposition : std::uint8_t { Untouched, Settled, Pending, Uncertain };
struct ScreenSubmission final {
 capture::Status status;
 ScreenDisposition disposition = ScreenDisposition::Untouched;
};
// One transfer owner per screen source, called in the Live command/device scope.
// Strict DMA samples the borrowed EGL image directly into a checked source-pool
// region. A persistent control resource orders GL and CUDA; no payload moves
// through that gate. Other screen routes retain their private CUDA context.
// Every call restores the exact caller context.
// Destination readiness follows the supplied stream.
// settle() releases the preceding submission, including its exact source lease.
class ScreenFrameTransfer final {
public:
 ScreenFrameTransfer(int cuda_device, frameworks::gpu::TerminalCudaRetirementAuthority& retirement, std::shared_ptr<LiveCudaReleaseStatus> release,
  capture::DesktopTransport route = capture::DesktopTransport::PipeWire, std::uint32_t windows = 3, std::uint32_t independent = 1);
 ~ScreenFrameTransfer();
 ScreenFrameTransfer(const ScreenFrameTransfer&) = delete;
 ScreenFrameTransfer& operator=(const ScreenFrameTransfer&) = delete;
 const std::vector<capture::ScreenDmaFormat>& dma_formats() const;
 [[nodiscard]] frameworks::gpu::DeviceDmaPool* direct_pool() const noexcept;
 [[nodiscard]] std::uint64_t producer_epoch() const noexcept;
 [[nodiscard]] bool publication_current() const noexcept;
 // The slot retains its private execution context through escaped readers.
 [[nodiscard]] std::shared_ptr<const ScreenCopyTarget::Allocation> allocate(imaging::VisualExtent, std::size_t pitch);
 // Settle the issuing submission and reserve output storage for the negotiated transport.
 [[nodiscard]] capture::Status prepare(capture::ScreenStorage, imaging::VisualExtent, std::stop_token withdrawn = {});
 // On kUnsupported the settled lease has already requested renegotiation.
 // Cancellation before submission or during input import returns kPermissionCancelled
 // only after releasing the read safely. Physical retirement failures stay terminal.
 // Only Uncertain requires retaining the grant in terminal custody.
 [[nodiscard]] ScreenSubmission submit(capture::ScreenFrameLease, imaging::VisualRegion, ScreenCopyTarget, std::stop_token stop = {});
 capture::Status settle(ScreenTransferTiming* timing = nullptr);
 // Final physical release in the same Live CUDA scope. Repeated close returns
 // the original retirement result, including any installed terminal custody.
 [[nodiscard]] capture::Status close();
 // Command entry failed. Transfer custody without touching driver or graphics state.
 [[nodiscard]] capture::Status lose_authority(cudaError_t failure);

private:
 struct Impl;
 frameworks::gpu::TerminalCudaRetirementLease retirement_;
 std::shared_ptr<Impl> impl_;
 capture::Status failure_{};
 capture::Status reserve(capture::ScreenStorage, imaging::VisualExtent, std::stop_token);
 void quarantine(capture::Status);
};
}  // namespace mmltk::backend::media::live
