#pragma once
#include "usb/usb_vram_uapi.h"
#include <cuda_runtime_api.h>
#include <cstdint>

namespace mmltk::backend::media::capture::capture_internal {
/// Check batch bounds, alignment, flags and completion identity before consuming USB DMA results.
[[nodiscard]] constexpr bool matching_usb_completion(const usb_vram_batch& batch,
                                                     const usb_vram_result& result) noexcept {
  return batch.count && batch.count <= USB_VRAM_DEPTH && !batch.reserved &&
         !(batch.flags & ~USB_VRAM_OBSERVE) && batch.sequence <= UINT64_MAX - batch.count &&
         batch.offset % USB_VRAM_CHUNK == 0 &&
         batch.offset < USB_VRAM_SLOT_BYTES * USB_VRAM_SLOTS &&
         batch.count * USB_VRAM_CHUNK <= USB_VRAM_SLOT_BYTES - batch.offset % USB_VRAM_SLOT_BYTES &&
         result.batch.sequence == batch.sequence && result.batch.count == batch.count &&
         result.batch.offset == batch.offset && result.batch.flags == batch.flags &&
         !result.batch.reserved;
}

/// Host-visible assembly accounting for payloads retained entirely in device storage.
struct UsbFrameLedger {
  /// Maximum number of transfer chunks fitting a single VRAM slot.
  static constexpr unsigned capacity = USB_VRAM_SLOT_BYTES / USB_VRAM_CHUNK;
  /// Completed byte lengths indexed by chunk position.
  std::uint32_t actual[capacity]{};
  /// End of the currently submitted chunk range.
  std::uint32_t count{};
  /// Number of chunks already consumed by the parser.
  std::uint32_t processed{};
  /// Required complete image size in bytes excluding UVC headers.
  std::uint32_t expected{};
  /// Maximum negotiated payload length in bytes including protocol data.
  std::uint32_t maximum{};
  /// Image bytes already compacted into the destination prefix.
  std::uint32_t copied{};
  /// Bytes consumed in the current unfinished payload.
  std::uint32_t payload{};
  /// UVC header flags retained through a multi-request payload.
  std::uint32_t flags{};
  /// Optional presentation timestamp in the device clock domain.
  std::uint32_t pts{};
  /// Optional device clock reference associated with the image.
  std::uint32_t scr{};
  /// Eleven-bit USB frame number associated with the clock sample.
  std::uint32_t sof{};
  /// Current UVC frame identifier, initially unknown.
  int fid = -1;
  /// Prior identifier used to recognize a genuine frame transition.
  int previous = -1;
  /// Number of incomplete images abandoned at a new frame boundary.
  std::uint32_t discarded{};
  /// First chunk belonging to the latest identified image.
  std::uint32_t start_chunk{};
  /// Index of the first sampled nonempty completion for diagnostics. These samples never establish
  /// frame validity or storage ownership.
  std::uint32_t observed_chunk{};
  /// Actual length in bytes of the sampled completion.
  std::uint32_t observed_actual{};
  /// First twelve available request bytes packed into little-endian diagnostic words.
  std::uint32_t observed_header[3]{};
  /// Enables optional header evidence independently of frame validation.
  bool diagnose{};
  /// Indicates a malformed header prevents trusting the next frame boundary.
  bool boundary_lost{};
  /// Marks the end of a payload carrying the end-of-frame flag.
  bool eof{};
  /// Prevents publication after a protocol, size or framing error.
  bool bad{};
  /// Indicates that a presentation timestamp was parsed.
  bool has_pts{};
  /// Indicates that a clock reference and USB frame number were parsed.
  bool has_scr{};

  /// Require a distinct complete frame with exact byte count, all chunks processed and no
  /// unresolved boundary.
  [[nodiscard]] bool complete(int previous_fid) const noexcept {
    return eof && !bad && !payload && processed == count && copied == expected && expected &&
           fid >= 0 && fid != previous_fid && !boundary_lost;
  }
};

/// Device workspace for parsing and compacting an image in its original slot.
struct UsbFrameAssembly {
  /// Shared protocol accounting copied between pinned host memory and the device.
  UsbFrameLedger ledger;

  /// Specifies the source skip and destination extent for one compacted transfer.
  struct Chunk {
    /// Number of leading UVC header bytes to omit.
    unsigned skip;
    /// Byte offset in the compacted image prefix.
    unsigned destination;
    /// Number of validated pixel bytes to move.
    unsigned length;
  };

  /// Per-chunk copy descriptions retained exclusively on the device.
  Chunk chunks[UsbFrameLedger::capacity];

  /// First chunk still contributing to this compaction wave.
  unsigned first;
  /// Exclusive end of the planned copy range.
  unsigned last;
};

/// Query safe cooperative launch width, selecting one block on devices without cooperative launch.
cudaError_t usb_frame_compaction_blocks(unsigned*);
/// Enqueues compaction for pending chunks and asynchronous ledger readback, requiring all three
/// buffers through stream completion.
cudaError_t compact_usb_frame(std::uint8_t*, UsbFrameAssembly*, UsbFrameLedger*, unsigned blocks,
                              cudaStream_t);
}  // namespace mmltk::backend::media::capture::capture_internal
#ifndef __CUDACC__
#include "backend/media/capture/detail/usb_capture.h"
#include "backend/media/capture/capture_session.h"
#include "backend/media/capture/status.h"
#include "common/io/scoped_fd.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "frameworks/gpu/memory/device_dma_pool.h"
#include <cstddef>
#include <memory>
#include <stop_token>

namespace mmltk::backend::media::capture::capture_internal {
/// Owns direct UVC reception, in-slot assembly and retirement on a selected GPU.
class UsbVramSession final {
public:
  /// Pairs a publishable image and conversion grant with the observed receive outcome.
  struct Frame {
    /// Device read granted only for a complete deliverable image.
    frameworks::gpu::DmaImageRead image;
    /// Companion destination reservation when conversion was requested or mandated by the source
    /// layout.
    frameworks::gpu::DeviceDmaPool::Lease conversion;
    /// Timing, corruption and delivery evidence including valid frames drained under pressure.
    UsbFrameObservation observation;
  };

  /// Requires UVC 1.00 bulk BGR24 or NV12 on a current exporter-backed GPU, rejects inverted NV12
  /// and reserves private drain capacity.
  UsbVramSession(int device, const usb_video_mode& mode, std::uint32_t pitch, std::uint32_t windows,
                 std::uint32_t independent, bool conversion, bool bottom_up);
  /// Attempt physical retirement and preserve unresolved backing through terminal ownership.
  ~UsbVramSession() noexcept;
  /// Prohibit duplicating direct producer and device reservations.
  UsbVramSession(const UsbVramSession&) = delete;
  /// Protect exclusive ownership of the active producer session.
  UsbVramSession& operator=(const UsbVramSession&) = delete;
  /// Report the resident host ledger capacity in bytes before retirement.
  [[nodiscard]] std::size_t locked_bytes() const noexcept;
  /// Take the producer descriptor and negotiate the supplied mode, recording the accepted payload
  /// limit.
  void start(common::io::ScopedFd session, usb_video_mode& mode);
  /// Drain active requests before committing the new interval and resetting frame tracking.
  void change_rate(usb_video_mode& mode);
  /// Receives into a publishable or private drain window, returning no image on stop or drop and
  /// throwing on lost admission or transfer failure.
  [[nodiscard]] Frame receive(std::stop_token, int stop_fd, const frameworks::gpu::CaptureDmaProof*,
                              const CaptureConfig* observation);
  /// Drain producer and GPU work, quarantining and retaining unresolved state on failure.
  [[nodiscard]] Status stop() noexcept;
  /// Mark the application pool unsafe after an unconfirmed consumer read, including after stream
  /// stop.
  void quarantine(cudaError_t) noexcept;

private:
  struct State;
  /// Shared physical resources transferable to terminal custody when ordinary retirement fails.
  std::shared_ptr<State> state_;
  /// Borrowed application pool retained beyond assembly teardown for late read failure reports.
  /// Stop can transfer assembly state to terminal custody without moving it.
  frameworks::gpu::DeviceDmaPool* failure_pool_{};
  /// Pre-reserved custody for resources left unsettled at shutdown.
  frameworks::gpu::ReservedCudaRetirement retirement_;
};
}  // namespace mmltk::backend::media::capture::capture_internal
#endif
