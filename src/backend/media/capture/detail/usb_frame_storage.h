#pragma once
#include "usb_rgb_writers.h"
#include "usb_pixel_upload.h"
#include "usb_capture.h"
#include "capture_slot_pool.h"
#include "capture_frame_pages.h"
#include "src/common/system/capture_worker_role.h"
#include "src/frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "src/frameworks/gpu/cuda/cuda_error.h"
#include "src/backend/media/capture/status.h"
#include "src/frameworks/gpu/memory/gdr_mapped_buffer.h"
#include "src/frameworks/gpu/memory/virtual_device_allocation.h"
#include <cuda_runtime_api.h>
#include <array>
#include <atomic>
#include <cstddef>
#include <memory>
#include <optional>
namespace mmltk::backend::media::capture::capture_internal {
// Each output owns either the H2D destination and its producer events, or a
// mapped GDR allocation and its write/read leases. Live retains the checked-out
// frame through the downstream GPU's last physical read.
struct UsbFrameStorage final {
 frameworks::gpu::VirtualDeviceAllocation allocation;
 std::unique_ptr<frameworks::gpu::GdrMappedBuffer> mapped;
 std::array<frameworks::gpu::GdrMappedBuffer::WriteLease, USB_WRITER_COUNT> writers;
 frameworks::gpu::GdrMappedBuffer::ReadLease read;
 std::array<cudaEvent_t, USB_WRITER_COUNT> finished{};
 bool writer_unsettled{};
 void allocate(CUcontext, int device, std::size_t bytes, bool use_gdr);
 cudaError_t wait_for_pixels(cudaStream_t downstream) const noexcept;
 Status release(cudaError_t& first_cuda_failure);
};
// Readiness joins all CPU readers before releasing the physical storage. Only
// registered request pages can remain GPU sources after the writers have joined.
class UsbCaptureStorage final {
public:
 struct Group {
  cudaEvent_t completion{};
  // Set before issuing a possibly partial CUDA submission and cleared only
  // after this group's event acknowledges every constituent request read.
  std::optional<unsigned> frame;
  cudaError_t query() noexcept;
 };
 struct Lane {
  cudaStream_t stream{};
  std::array<Group, USB_WRITER_CAPACITY> groups{};
  std::optional<cudaError_t> settlement;
  cudaError_t settle() noexcept;
 };
 usb_capture* ring{};
 void* transfer_base{};
 bool registered{}, kernel_settled{};
 std::unique_ptr<UsbFrameStorage[]> frames;
 std::array<Lane, USB_WRITER_COUNT> lanes{};
 void upload(unsigned index, unsigned entry, const usb_pixel_work& work, CaptureFramePages& staging, auto observe) {
  auto& lane = lanes[index];
  auto& group = lane.groups[entry];
  auto& destination = frames[work.slot];
  auto prepared = work;
  if (!registered) {
   auto* page = staging.data(work.slot);
   usb_writer_stage(page, &work);
   observe(UsbWork::Staged);
   prepared.source = page + work.offset;
  }
  group.frame = work.slot;
  frameworks::gpu::ensure_cuda_ok(upload_usb_pixels(lane.stream, reinterpret_cast<std::uint8_t*>(destination.allocation.data()), prepared), "upload completed USB range");
  observe(UsbWork::Uploaded);
  frameworks::gpu::ensure_cuda_ok(cudaEventRecord(destination.finished[index], lane.stream), "record USB frame writer completion");
  frameworks::gpu::ensure_cuda_ok(cudaEventRecord(group.completion, lane.stream), "record USB request read completion");
 }
 void remember_cuda_failure(cudaError_t) noexcept;
 Status settle_writers(CaptureFramePages&);
 // Consumes the owner's reference. Failed physical retirement installs the
 // remaining backing and handles into terminal CUDA custody.
 static Status retire(std::shared_ptr<UsbCaptureStorage>&, usb_file, common::system::CaptureUsbFunction, bool last_close_owned, const CaptureSlotPool&);
 frameworks::gpu::TerminalCudaRetirementFact retirement() const noexcept { return terminal_.fact(); }

private:
 Status release(usb_file, common::system::CaptureUsbFunction, bool last_close_owned, const CaptureSlotPool&);
 cudaError_t writer_failure_ = cudaSuccess;
 bool outstanding_upload_{};
 std::atomic<cudaError_t> first_cuda_failure_{cudaSuccess};
 frameworks::gpu::TerminalCudaRetirementOwner terminal_{1};
 frameworks::gpu::TerminalCudaRetirementLease quarantine_ = frameworks::gpu::ReserveTerminalCudaLease(terminal_);
};
}  // namespace mmltk::backend::media::capture::capture_internal
