#pragma once
#include "usb_rgb_writers.h"
#include "usb_pixel_upload.h"
#include "backend/media/capture/detail/usb_capture.h"
#include "backend/media/capture/session/capture_slot_pool.h"
#include "backend/media/capture/session/capture_frame_pages.h"
#include "common/system/capture_worker_role.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include "backend/media/capture/status.h"
#include "frameworks/gpu/memory/gdr_mapped_buffer.h"
#include "frameworks/gpu/memory/virtual_device_allocation.h"
#include <cuda.h>
#include <cuda_runtime_api.h>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>

namespace mmltk::backend::media::capture::capture_internal {
/// Owns one device image and the writer resources needed until its last downstream read. Each
/// output holds either the upload destination and producer events or a mapped allocation with its
/// leases.
struct UsbFrameStorage final {
  /// Device allocation receiving pixels on the CUDA upload path.
  frameworks::gpu::VirtualDeviceAllocation allocation;
  /// Optional GPU mapping used for direct CPU stores.
  std::unique_ptr<frameworks::gpu::GdrMappedBuffer> mapped;
  /// Exclusive mapped byte ranges retained until the corresponding writes settle.
  std::array<frameworks::gpu::GdrMappedBuffer::WriteLease, USB_WRITER_COUNT> writers;
  /// Mapped image borrow retained through the consumer’s physical read.
  frameworks::gpu::GdrMappedBuffer::ReadLease read;
  /// Per-writer CUDA events ordering subsequent reads of the uploaded image.
  std::array<cudaEvent_t, USB_WRITER_COUNT> finished{};
  /// Prevents ordinary release after producer completion could not be proved.
  bool writer_unsettled{};
  /// Creates a device allocation with completion events or a GDR driver mapping, rejecting
  /// whole-buffer DMA-BUF synchronization for disjoint writers.
  void allocate(CUcontext, int device, std::size_t bytes, bool use_gdr);
  /// Order downstream work after every upload event, returning the first CUDA error.
  cudaError_t wait_for_pixels(cudaStream_t downstream) const noexcept;
  /// Retire settled mapping or device resources and preserve the first CUDA failure for the owner.
  Status release(cudaError_t& first_cuda_failure);
};

/// Coordinates request, stream and image retirement after CPU writers have joined. Only registered
/// request pages may remain GPU sources after that join.
class UsbCaptureStorage final {
public:
  /// Tracks the physical completion of a group of adjacent pixel ranges.
  struct Group {
    /// CUDA event covering every host read submitted for this group.
    cudaEvent_t completion{};
    /// Destination index held from the first attempted submission through confirmed completion. The
    /// group event must cover every constituent request read.
    std::optional<unsigned> frame;
    /// Poll the event and clear the destination obligation only on success.
    cudaError_t query() noexcept;
  };

  /// Owns CUDA submission and completion state for one pixel writer.
  struct Lane {
    /// Nonblocking upload stream assigned to this writer.
    cudaStream_t stream{};
    /// Completion records indexed by the queue’s leading entry for each submitted span.
    std::array<Group, USB_WRITER_CAPACITY> groups{};
    /// Latest stream synchronization outcome, absent before the first attempt.
    std::optional<cudaError_t> settlement;
    /// Synchronize the writer stream, reusing proven success and retrying prior failures.
    cudaError_t settle() noexcept;
  };

  /// USB request ring retained until kernel and registered source reads settle.
  usb_capture* ring{};
  /// Base of the transfer mapping used for CUDA registration.
  void* transfer_base{};
  /// Indicates CUDA can read transfer pages directly without staging.
  bool registered{};
  /// Records positive evidence that the kernel has relinquished the submitted requests.
  bool kernel_settled{};
  /// Per-slot device allocations and write dependencies for assembled USB images.
  std::unique_ptr<UsbFrameStorage[]> frames;
  /// CUDA upload state for each writer role.
  std::array<Lane, USB_WRITER_COUNT> lanes{};

  /// Stage unregistered bytes if needed, enqueue the upload and record frame and request completion
  /// events.
  void upload(unsigned index, unsigned entry, const usb_pixel_work& work,
              CaptureFramePages& staging, auto observe) {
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
    frameworks::gpu::ensure_cuda_ok(
        upload_usb_pixels(lane.stream,
                          reinterpret_cast<std::uint8_t*>(destination.allocation.data()), prepared),
        "upload completed USB range");
    observe(UsbWork::Uploaded);
    frameworks::gpu::ensure_cuda_ok(cudaEventRecord(destination.finished[index], lane.stream),
                                    "record USB frame writer completion");
    frameworks::gpu::ensure_cuda_ok(cudaEventRecord(group.completion, lane.stream),
                                    "record USB request read completion");
  }

  /// Latch the earliest non-success CUDA result for retirement diagnostics.
  void remember_cuda_failure(cudaError_t) noexcept;
  /// Synchronize writer lanes and isolate destinations and staging pages whose reads remain
  /// unproved.
  Status settle_writers(CaptureFramePages&);
  /// Consume the owner reference and place remaining resources in terminal custody if physical
  /// release fails.
  static Status retire(std::shared_ptr<UsbCaptureStorage>&, usb_file,
                       common::system::CaptureUsbFunction, bool last_close_owned,
                       const CaptureSlotPool&);

  /// Return the reserved CUDA retirement fact for tracking unresolved ownership.
  frameworks::gpu::TerminalCudaRetirementFact retirement() const noexcept {
    return terminal_.owner.fact();
  }

private:
  /// Release claimed interfaces and only those transfer, stream and frame resources proven safe.
  Status release(usb_file, common::system::CaptureUsbFunction, bool last_close_owned,
                 const CaptureSlotPool&);
  /// First writer synchronization error retained for cleanup reporting.
  cudaError_t writer_failure_ = cudaSuccess;
  /// Marks a potentially incomplete upload that can prevent unregistering request storage.
  bool outstanding_upload_{};
  /// First CUDA failure reported across concurrent writers and cleanup.
  std::atomic<cudaError_t> first_cuda_failure_{cudaSuccess};
  /// Reserved terminal ownership for resources that cannot safely be freed.
  frameworks::gpu::ReservedCudaRetirement terminal_;
};
}  // namespace mmltk::backend::media::capture::capture_internal
