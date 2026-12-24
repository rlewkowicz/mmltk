#pragma once
#include "platform/gpu-dma/usb/usb_vram_uapi.h"
#include <cuda_runtime_api.h>
#include <cstdint>
namespace mmltk::backend::media::capture::capture_internal {
[[nodiscard]] constexpr bool matching_usb_completion(const usb_vram_batch& batch, const usb_vram_result& result) noexcept {
 return batch.count && batch.count <= USB_VRAM_DEPTH && !batch.reserved && !(batch.flags & ~USB_VRAM_OBSERVE) && batch.sequence <= UINT64_MAX - batch.count && batch.offset % USB_VRAM_CHUNK == 0 &&
        batch.offset < USB_VRAM_SLOT_BYTES * USB_VRAM_SLOTS && batch.count * USB_VRAM_CHUNK <= USB_VRAM_SLOT_BYTES - batch.offset % USB_VRAM_SLOT_BYTES && result.batch.sequence == batch.sequence &&
        result.batch.count == batch.count && result.batch.offset == batch.offset && result.batch.flags == batch.flags && !result.batch.reserved;
}
// Only completion metadata crosses the host boundary. Payload remains in the
// issued slot, including headers and bytes belonging to a rejected frame.
struct UsbFrameLedger {
 static constexpr unsigned capacity = USB_VRAM_SLOT_BYTES / USB_VRAM_CHUNK;
 std::uint32_t actual[capacity]{};
 std::uint32_t count{}, processed{}, expected{}, maximum{}, copied{}, payload{}, flags{}, pts{}, scr{}, sof{};
 int fid = -1, previous = -1;
 std::uint32_t discarded{}, start_chunk{};
 // Opt-in first nonempty USB request evidence, returned with the existing ledger.
 // These observations never participate in frame validity or storage custody.
 std::uint32_t observed_chunk{}, observed_actual{}, observed_header[3]{};
 bool diagnose{};
 bool boundary_lost{};
 bool eof{}, bad{}, has_pts{}, has_scr{};
 [[nodiscard]] bool complete(int previous_fid) const noexcept {
  return eof && !bad && !payload && processed == count && copied == expected && expected && fid >= 0 && fid != previous_fid && !boundary_lost;
 }
};
// Device-only copy descriptors; no pixel storage or additional host transfer.
struct UsbFrameAssembly {
 UsbFrameLedger ledger;
 struct Chunk {
  unsigned skip, destination, length;
 } chunks[UsbFrameLedger::capacity];
 unsigned first, last;
};
cudaError_t usb_frame_compaction_blocks(unsigned*);
cudaError_t compact_usb_frame(std::uint8_t*, UsbFrameAssembly*, UsbFrameLedger*, unsigned blocks, cudaStream_t);
}  // namespace mmltk::backend::media::capture::capture_internal
#ifndef __CUDACC__
#include "usb_capture.h"
#include "src/backend/media/capture/capture_session.h"
#include "src/backend/media/capture/status.h"
#include "src/common/io/scoped_fd.h"
#include "src/frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include <memory>
#include <stop_token>
namespace mmltk::backend::media::capture::capture_internal {
class UsbVramSession final {
public:
 struct Frame {
  frameworks::gpu::DmaImageRead image;
  frameworks::gpu::DeviceDmaPool::Lease conversion;
  UsbFrameObservation observation;
 };
 UsbVramSession(int device, const usb_video_mode& mode, std::uint32_t pitch, std::uint32_t windows, std::uint32_t independent, bool conversion, bool bottom_up);
 ~UsbVramSession() noexcept;
 UsbVramSession(const UsbVramSession&) = delete;
 UsbVramSession& operator=(const UsbVramSession&) = delete;
 [[nodiscard]] std::size_t locked_bytes() const noexcept;
 void start(common::io::ScopedFd session, usb_video_mode& mode);
 void change_rate(usb_video_mode& mode);
 [[nodiscard]] Frame receive(std::stop_token, int stop_fd, const frameworks::gpu::CaptureDmaProof*, const CaptureConfig* observation);
 [[nodiscard]] Status stop() noexcept;
 void quarantine(cudaError_t) noexcept;

private:
 struct State;
 std::shared_ptr<State> state_;
 // The application owns this pool beyond the last checked-out slot. Stop
 // can transfer the assembly state to terminal custody without moving it.
 frameworks::gpu::DeviceDmaPool* failure_pool_{};
 frameworks::gpu::TerminalCudaRetirementOwner retirement_{1};
 frameworks::gpu::TerminalCudaRetirementLease custody_ = frameworks::gpu::ReserveTerminalCudaLease(retirement_);
};
}  // namespace mmltk::backend::media::capture::capture_internal
#endif
