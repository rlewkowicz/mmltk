#include "capture_session_impl.hpp"
#include "detail/usb_capture.h"
#include "detail/usb_video.h"
#include "usb/usb_vram_session.h"
#include "usb/usb_frame_progress.h"
#include "usb/usb_frame_storage.h"
#include "common/io/event_fd.h"
#include "usb/usb_pixel_upload.h"
#include "common/io/scoped_fd.h"
#include "common/system/capture_worker_placement.h"
#include "frameworks/gpu/memory/gdr_mapped_buffer.h"
#include "frameworks/gpu/memory/virtual_device_allocation.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include <linux/usbdevice_fs.h>
#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <fcntl.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <optional>
#include <span>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <utility>
#include <format>
#include <spdlog/spdlog.h>
import mmltk.common.logging.mmltk_logging;

namespace mmltk::backend::media::capture {
cudaError_t capture_internal::upload_usb_pixels(cudaStream_t stream, std::uint8_t* destination,
                                                const usb_pixel_work& work) {
  destination += work.offset;
  if (work.step == 1)
    return cudaMemcpyAsync(destination, work.source, work.count, cudaMemcpyHostToDevice, stream);
  return cudaMemcpy2DAsync(destination, work.step, work.source, work.step, 1, work.count,
                           cudaMemcpyHostToDevice, stream);
}
/// GPU buffers, DMA reservations and CUDA errors used by the direct USB owner.
namespace gpu = frameworks::gpu;
/// Capture worker placement and USB function identity support.
namespace sys = common::system;
/// Filesystem operations used to locate USB descriptors and device metadata.
namespace fs = std::filesystem;
/// Per-slot ownership phases shared by USB publication and capture consumers.
using capture_internal::CaptureSlotPhase;
/// Convert a USB slot transition to its atomic state representation.
using capture_internal::CaptureSlotPhaseValue;

namespace {
/// Throw a system error identifying the operation when a USB helper returns an errno.
void check_usb(int result, const char* what) {
  if (result)
    throw std::system_error(result, std::generic_category(), what);
}

/// Read a USB address component from sysfs, throwing if missing or outside the range one through
/// 999.
unsigned read_number(const fs::path& path) {
  unsigned value{};
  if (!(std::ifstream(path) >> value) || value == 0 || value > 999)
    throw std::runtime_error("unavailable USB device address");
  return value;
}
}  // namespace

void capture_internal::UsbFrameStorage::allocate(CUcontext context, int device, std::size_t bytes,
                                                 bool use_gdr) {
  if (use_gdr) {
    mapped = std::make_unique<gpu::GdrMappedBuffer>(context);
    mapped->ensure_bytes(bytes);
    if (mapped->uses_dmabuf())
      throw gpu::GdrTransportUnavailable(
          "disjoint USB writers require the GDR driver mapping; DMA-BUF sync covers the entire "
          "buffer");
  } else {
    const auto result = allocation.Allocate(device, bytes);
    gpu::ensure_cuda_ok(static_cast<cudaError_t>(result), "allocate USB capture device frame");
    for (auto& event : finished)
      gpu::ensure_cuda_ok(cudaEventCreateWithFlags(&event, cudaEventDisableTiming),
                          "create USB frame event");
  }
}

cudaError_t capture_internal::UsbFrameStorage::wait_for_pixels(
    cudaStream_t downstream) const noexcept {
  if (!mapped) {
    for (auto event : finished) {
      const auto status = cudaStreamWaitEvent(downstream, event, 0);
      if (status != cudaSuccess)
        return status;
    }
  }
  return cudaSuccess;
}

Status capture_internal::UsbFrameStorage::release(cudaError_t& first_cuda_failure) {
  if (mapped) {
    writers = {};
    read.release_settled();
    try {
      mapped->close();
    } catch (const std::exception& e) {
      return {StatusCode::kCudaError, e.what()};
    }
  }
  Status status{};
  for (auto& event : finished)
    if (event) {
      const auto result = cudaEventDestroy(event);
      if (result == cudaSuccess)
        event = nullptr;
      else {
        if (first_cuda_failure == cudaSuccess)
          first_cuda_failure = result;
        RetainFirstError(status, MakeCudaStatus(result, "release USB frame event"));
      }
    }
  const auto freed = allocation.Release();
  if (freed != CUDA_SUCCESS) {
    const auto result = static_cast<cudaError_t>(freed);
    if (first_cuda_failure == cudaSuccess)
      first_cuda_failure = result;
    RetainFirstError(status, MakeCudaStatus(result, "release USB frame allocation"));
  }
  return status;
}

cudaError_t capture_internal::UsbCaptureStorage::Group::query() noexcept {
  const auto status = cudaEventQuery(completion);
  if (status == cudaSuccess)
    frame.reset();
  return status;
}

cudaError_t capture_internal::UsbCaptureStorage::Lane::settle() noexcept {
  if (settlement != cudaSuccess)
    settlement = cudaStreamSynchronize(stream);
  return *settlement;
}

void capture_internal::UsbCaptureStorage::remember_cuda_failure(cudaError_t status) noexcept {
  if (status == cudaSuccess)
    return;
  auto expected = cudaSuccess;
  first_cuda_failure_.compare_exchange_strong(expected, status, std::memory_order_relaxed);
}

Status capture_internal::UsbCaptureStorage::settle_writers(CaptureFramePages& staging) {
  for (auto& lane : lanes) {
    if (!lane.stream)
      continue;
    const auto status = lane.settle();
    if (status == cudaSuccess)
      continue;
    if (writer_failure_ == cudaSuccess)
      writer_failure_ = status;
    remember_cuda_failure(status);
    for (const auto& group : lane.groups) {
      if (!group.frame)
        continue;
      outstanding_upload_ = true;
      frames[*group.frame].writer_unsettled = true;
      if (!registered)
        staging.quarantine(*group.frame, status);
    }
  }
  return writer_failure_ == cudaSuccess
             ? Status{}
             : MakeCudaStatus(writer_failure_, "settle USB writer device reads");
}

Status capture_internal::UsbCaptureStorage::release(usb_file file, sys::CaptureUsbFunction function,
                                                    bool last_close_owned,
                                                    const CaptureSlotPool& slots) {
  Status failure{};
  // Explicitly release both video interfaces even if a pending reader keeps
  // an mmap-backed request ring and its open file description alive.
  if (file.fd >= 0 && function.direct()) {
    const int stream_error = function.kernel_session ? 0
                             : ring ? usb_capture_release_stream(ring, function.stream)
                                    : usb_video_release_interface(file, function.stream);
    if (!function.kernel_session && !stream_error)
      kernel_settled = true;
    const int control_error = usb_video_release_interface(file, function.control);
    for (auto error : {stream_error, control_error}) {
      if (error && error != EINVAL && error != ENODEV)
        RetainFirstError(failure, MakeErrnoStatus(StatusCode::kInternalError,
                                                  "release selected USB video interface", error));
    }
  }
  if (!kernel_settled && !last_close_owned)
    RetainFirstError(failure, {StatusCode::kInternalError,
                               "USB transfer retirement acknowledgement unavailable"});
  const auto release_cuda = [&](cudaError_t error, const char* operation) {
    if (error == cudaSuccess)
      return true;
    remember_cuda_failure(error);
    RetainFirstError(failure, MakeCudaStatus(error, operation));
    return false;
  };
  if (writer_failure_ != cudaSuccess)
    RetainFirstError(failure, MakeCudaStatus(writer_failure_, "settle USB writer device reads"));
  usb_capture_finish_input(ring);
  if (kernel_settled && (!registered || !outstanding_upload_)) {
    if (registered &&
        release_cuda(cudaHostUnregister(transfer_base), "unregister USB transfer mapping"))
      registered = false;
    if (!registered) {
      usb_capture_destroy(std::exchange(ring, nullptr));
      transfer_base = nullptr;
    }
  } else {
    RetainFirstError(failure,
                     {StatusCode::kCudaError,
                      "USB request storage retained with unconfirmed physical completion"});
  }
  for (auto& lane : lanes) {
    for (auto& group : lane.groups) {
      if (lane.settlement != cudaSuccess && group.frame)
        continue;
      if (group.completion &&
          release_cuda(cudaEventDestroy(group.completion), "release USB writer event"))
        group.completion = nullptr;
    }
    if (lane.stream && lane.settlement == cudaSuccess &&
        release_cuda(cudaStreamDestroy(lane.stream), "release USB writer stream"))
      lane.stream = nullptr;
  }
  for (std::uint32_t i = 0; frames && i < slots.size(); ++i) {
    if (frames[i].writer_unsettled)
      continue;
    if (slots[i].phase.load() == CaptureSlotPhaseValue(CaptureSlotPhase::kQuarantined)) {
      RetainFirstError(failure, {StatusCode::kCudaError,
                                 "USB device frame retained with an unconfirmed downstream read"});
      continue;
    }
    cudaError_t frame_error = cudaSuccess;
    RetainFirstError(failure, frames[i].release(frame_error));
    remember_cuda_failure(frame_error);
  }
  return failure;
}

Status capture_internal::UsbCaptureStorage::retire(std::shared_ptr<UsbCaptureStorage>& owner,
                                                   usb_file file, sys::CaptureUsbFunction function,
                                                   bool last_close_owned,
                                                   const CaptureSlotPool& slots) {
  auto storage = std::move(owner);
  Status result{};
  try {
    result = storage->release(file, function, last_close_owned, slots);
  } catch (const std::exception& e) {
    result = {StatusCode::kInternalError, e.what()};
  }
  if (!result.ok()) {
    const auto error = storage->first_cuda_failure_.load(std::memory_order_relaxed);
    auto lease = std::move(storage->terminal_.lease);
    std::move(lease).Install(gpu::TerminalCudaCustody::Share(std::move(storage)),
                             error == cudaSuccess ? cudaErrorUnknown : error);
  }
  return result;
}

/// Coordinates one direct camera’s USB claims, frame pipeline and device storage.
struct CaptureSession::Impl::Usb final {
  /// Fixed number of pixel writers matched to supervised worker roles.
  static constexpr auto lanes = sys::capture_writer_roles.size();
  static_assert(lanes == USB_WRITER_COUNT);

  /// Per-slot timing and byte accounting for a sampled USB image.
  struct Frame {
    /// Whether this frame collects optional writer and device timing.
    bool sample{};
    /// Sampled UVC timestamps retained until all writers have settled.
    usb_frame_clock device_clock{};
    /// Reap timestamp in nanoseconds for the first observed pixel range.
    std::uint64_t first_chunk{};
    /// Latest contributing request completion time in nanoseconds.
    std::uint64_t last_request{};
    /// Number of pixel bytes assigned to writers for this image.
    std::uint64_t dispatched{};
    /// First observed write timestamp in nanoseconds per lane.
    std::array<std::uint64_t, lanes> first_write{};
    /// First completion timestamp in nanoseconds per writer.
    std::array<std::uint64_t, lanes> first_settled{};
    /// Start time in nanoseconds of each lane’s first mapped store.
    std::array<std::uint64_t, lanes> first_store_begin{};
  };

  /// Runs one bounded pixel submission queue on its assigned worker.
  struct Writer {
    /// Owning USB pipeline, which must outlive this worker.
    Usb* capture{};
    /// Zero-based writer role indexing the per-frame observations and transfer resources.
    unsigned lane{};
    /// Borrowed stream and completion groups for this writer.
    capture_internal::UsbCaptureStorage::Lane* dma{};
    /// Locked producer-consumer work ring retained until the thread joins.
    usb_writer* queue{};
    /// Worker executing submissions and settling device operations.
    std::thread thread;
    /// Signals completed startup or an error available for the owner to inspect.
    std::atomic<bool> started{};
    /// Publishes a worker fault to the acquisition loop.
    std::atomic<bool> failed{};
    /// Diagnostic retained before publishing failure to the readiness owner.
    std::string error;
    /// Exception propagated when activation cannot establish worker placement.
    std::exception_ptr startup_failure;
    /// Failure encountered while settling or leaving the worker role.
    std::string retirement_error;

    /// Write a pixel range through the frame mapping or enqueue an upload with optional
    /// measurement.
    int submit(unsigned entry, const usb_pixel_work& work) {
      auto& frame = capture->frames[work.slot];
      auto& pixels = capture->storage->frames[work.slot];
      const bool sample = frame.sample;
      if (pixels.mapped) {
        const auto before = sample ? capture_internal::NowNs() : 0;
        pixels.writers[lane].write(work.offset, std::as_bytes(std::span(work.source, work.count)));
        if (sample) {
          const auto began = capture_internal::NowNs();
          if (!frame.first_write[lane]) {
            frame.first_write[lane] = began;
            frame.first_store_begin[lane] = before;
          }
          if (!frame.first_settled[lane])
            frame.first_settled[lane] = began;
          capture->session.config.observe_usb_work(UsbWork::MappedStore, began, work.count, 0);
        }
        return 0;
      }
      capture->storage->upload(lane, entry, work, capture->session.frame_pages_, [&](UsbWork kind) {
        if (!sample)
          return;
        const auto stamp = capture_internal::NowNs();
        if (kind == UsbWork::Uploaded && !frame.first_write[lane])
          frame.first_write[lane] = stamp;
        capture->session.config.observe_usb_work(kind, stamp, work.count, 0);
      });
      return 0;
    }

    /// Retain the CUDA failure for storage quarantine and owner diagnostics.
    void cuda_failure(cudaError_t code, std::string message) {
      capture->session.RetainUsbCudaFailure(code, message);
      error = std::move(message);
    }

    /// Install the lane’s callbacks, completion events and thread before enabling work.
    void init(Usb& owner, unsigned index) {
      capture = &owner;
      lane = index;
      dma = &owner.storage->lanes[index];
      queue = usb_writer_create({this,
                                 [](void* ctx, unsigned entry, const usb_pixel_work* work) -> int {
                                   auto& self = *static_cast<Writer*>(ctx);
                                   try {
                                     return self.submit(entry, *work);
                                   } catch (const gpu::CudaError& e) {
                                     self.cuda_failure(e.status(), e.what());
                                     return EIO;
                                   } catch (const std::exception& e) {
                                     self.error = e.what();
                                     return EIO;
                                   }
                                 },
                                 [](void* ctx, unsigned entry) -> int {
                                   auto& self = *static_cast<Writer*>(ctx);
                                   if (self.capture->gdr())
                                     return 0;
                                   auto status = self.dma->groups[entry].query();
                                   if (status == cudaErrorNotReady)
                                     return EAGAIN;
                                   if (status == cudaSuccess)
                                     return 0;
                                   self.cuda_failure(status,
                                                     std::string("query USB upload completion: ") +
                                                         cudaGetErrorString(status));
                                   return EIO;
                                 },
                                 [](void* ctx, const usb_pixel_work* work) {
                                   auto& writer = *static_cast<Writer*>(ctx);
                                   auto& usb = *writer.capture;
                                   auto& frame = usb.frames[work->slot];
                                   if (frame.sample && !frame.first_settled[writer.lane])
                                     frame.first_settled[writer.lane] = capture_internal::NowNs();
                                   usb.pipeline.release(*work);
                                 }});
      if (!queue)
        throw std::system_error(errno, std::generic_category(), "allocate locked USB writer queue");
      owner.pipeline.writer(index, queue);
      if (!owner.gdr()) {
        gpu::ensure_cuda_ok(cudaStreamCreateWithFlags(&dma->stream, cudaStreamNonBlocking),
                            "create USB upload stream");
        for (auto& group : dma->groups)
          gpu::ensure_cuda_ok(cudaEventCreateWithFlags(&group.completion, cudaEventDisableTiming),
                              "create USB request event");
      }
      thread = std::thread([this] { run(); });
    }

    /// Establish placement after activation, service the writer and settle submitted reads before
    /// exit.
    void run() noexcept {
      try {
        gpu::ensure_cuda_ok(cudaSetDevice(capture->execution.device),
                            "initialize USB writer CUDA device");
        capture->enabled.wait(false, std::memory_order_acquire);
        if (!capture->stopping.load()) {
          sys::CaptureWorkerPlacement placement(
              sys::capture_writer_roles[lane], capture->execution.placement.numa_node,
              capture->file.get(), capture->execution.pci_identity, capture->function);
          placement.ready(usb_writer_storage_bytes());
          started.store(true, std::memory_order_release);
          started.notify_one();
          while (!capture->stopping.load(std::memory_order_acquire)) {
            if (usb_writer_step(queue)) {
              capture->session.RetainFirstFailure(capture->session.active_identity(),
                                                  {StatusCode::kStreamError, error});
              failed.store(true, std::memory_order_release);
              break;
            }
          }
          // Queued but unsubmitted work is discarded on stop. Submitted reads
          // settle before the worker gives up its placement or any storage.
          if (dma->stream)
            gpu::ensure_cuda_ok(dma->settle(), "settle USB writer stream");
          placement.leave();
        }
      } catch (const std::exception& e) {
        if (!started.load(std::memory_order_relaxed))
          startup_failure = std::current_exception();
        else {
          retirement_error = e.what();
          if (const auto* cuda = dynamic_cast<const gpu::CudaError*>(&e))
            capture->session.RetainUsbCudaFailure(cuda->status(), retirement_error);
        }
        if (!failed.load(std::memory_order_relaxed)) {
          error = e.what();
          failed.store(true, std::memory_order_release);
        }
      }
      started.store(true, std::memory_order_release);
      started.notify_one();
    }
  };

  /// Parent session owning publication state, user configuration and cancellation.
  Impl& session;
  /// GPU device identity and CPU placement selected for direct transfer.
  gpu::DeviceExecution execution;
  /// Owned usbfs descriptor shared with capture workers through borrowed handles.
  common::io::ScopedFd file;
  /// Verified USB interface identity used for placement and stream retirement.
  sys::CaptureUsbFunction function{};
  /// Exact streaming mode matched against the opened camera.
  usb_video_mode mode{};
  /// Optional direct device path replacing the host request and writer pipeline.
  std::unique_ptr<capture_internal::UsbVramSession> vram;
  /// Shared request backing and upload resources retained through final retirement.
  std::shared_ptr<capture_internal::UsbCaptureStorage> storage =
      std::make_shared<capture_internal::UsbCaptureStorage>();
  /// Signals that ring startup may have submitted requests requiring cancellation.
  bool submitted{};
  /// Total image rows used to divide work among mapped writers.
  std::size_t rows{};
  /// Number of host-pipeline frame slots with per-frame accounting.
  std::size_t frame_count{};
  /// Observation state indexed by the selected destination slot.
  std::unique_ptr<Frame[]> frames;
  /// Disjoint mapped byte regions available to individual pixel writers.
  std::array<gpu::GdrMappedBuffer::WriteRange, lanes> bands{};
  /// Per-lane queues and workers started for non-VRAM routes.
  std::array<Writer, lanes> workers{};
  /// Tracks decoded frames and request borrows until writer and publication settlement.
  UsbCaptureFrames<Usb> pipeline{*this,
                                 session.slots_,
                                 session.filled_mutex_,
                                 session.shutdown_,
                                 session.rate_limit_,
                                 session.config.arrival};
  /// Opens the worker startup barrier after mode commitment or shutdown.
  std::atomic<bool> enabled{};
  /// Requests that workers leave their service loops and settle submitted work.
  std::atomic<bool> stopping{};
  /// Combines per-frame publication accounting into one wakeup per drain.
  UsbDrain publications{session};

  /// Check direct route evidence and active HDMI identity, binding the committed mode or stopping
  /// on withdrawal.
  void verify_mode(std::uint32_t interval, bool active, bool committed = false) {
    auto& config = session.config;
    if (config.qualification_requested && !config.qualification)
      return;
    if ((config.automatic_camera || config.qualification) &&
        (!config.camera.proof || !config.camera.proof->current()))
      throw std::system_error(ENOTSUP, std::generic_category(), "camera DMA proof changed");
    if (active || !config.query_usb_input) {
      auto actual = config.usb_mode(session.snapshot_format(), interval);
      if (!config.active_hdmi)
        throw std::runtime_error("camera DMA requires verified active HDMI");
      if (config.qualification) {
        // Only the post-start check sees the final hardware commitment.
        if (committed)
          config.qualification->bind(std::move(actual));
      } else if (config.automatic_camera) {
        auto& negotiated = config.camera.decision.capability.identity.negotiated_format;
        if (negotiated.empty())
          negotiated = std::move(actual);
        else if (actual != negotiated)
          throw std::system_error(ENOTSUP, std::generic_category(), "camera DMA mode changed");
      }
    }
    if (!active && config.camera.proof)
      config.camera.proof->Observe([owner = &session, identity = session.active_identity()] {
        owner->RetainFirstFailure(identity,
                                  capture_internal::MakeStatus(StatusCode::kUnsupported,
                                                               "camera DMA admission withdrawn"));
        static_cast<void>(owner->request_stop(identity));
      });
  }

  /// Reap timestamp in nanoseconds restored for the current ordered delivery.
  std::uint64_t reaped_ns{};
  /// Keeps observation enabled through the end of a sampled frame.
  bool sampling_frame{};

  /// Borrow the owning session and copy the selected device execution facts.
  explicit Usb(Impl& owner, const gpu::DeviceExecution& device)
      : session(owner), execution(device) {}

  /// Borrow the active USB descriptor and configured ioctl hook for a transport call.
  usb_file opened() const {
    return {file.get(), session.config.device_api.context, session.config.device_api.ioctl};
  }

  /// Require frame and work observers and a positive observation gate.
  bool observing() const {
    return session.config.observe_usb && session.config.observe_usb_work &&
           session.config.usb_observing && session.config.usb_observing();
  }

  /// Check whether this route writes mapped GPU rows directly.
  bool gdr() const { return session.transport_ == CaptureTransport::UsbGdrRows; }

  /// Verify the USB mode and prepare the selected direct storage or request ring and writer
  /// resources.
  void prepare() {
    const auto physical = fs::canonical(fs::path("/sys/bus/usb/devices") / session.link_.usb_path);
    char path[32]{};
    std::snprintf(path, sizeof(path), "/dev/bus/usb/%03u/%03u", read_number(physical / "busnum"),
                  read_number(physical / "devnum"));
    file.reset(::open(path, O_RDWR | O_CLOEXEC | O_NONBLOCK));
    if (file.get() < 0)
      throw std::system_error(errno, std::generic_category(), "open selected USB device");
    struct stat info{};
    if (::fstat(file.get(), &info) || !S_ISCHR(info.st_mode) ||
        !fs::equivalent(physical,
                        fs::path("/sys/dev/char") / (std::to_string(major(info.st_rdev)) + ":" +
                                                     std::to_string(minor(info.st_rdev)))))
      throw std::runtime_error("selected video and opened USB device identities differ");
    const auto& selected = session.usb_mode_;
    mode = selected;
    const std::size_t stride = session.format_.bytes_per_line;
    mode.interval = usb_video_ticks(session.negotiated_rate_.load());
    if (!mode.interval || session.format_.size_image > UINT32_MAX)
      throw std::system_error(ENOTSUP, std::generic_category(),
                              "direct capture cannot represent selected frame size or interval");
    const auto nv12 = mode.fourcc == V4L2_PIX_FMT_NV12;
    rows = mode.height + (nv12 ? mode.height / 2 : 0);
    if ((!nv12 && mode.fourcc != V4L2_PIX_FMT_BGR24) ||
        mode.frame_bytes != session.format_.size_image ||
        (nv12 && ((mode.width | mode.height) & 1u)) ||
        stride < std::size_t{mode.width} * (nv12 ? 1u : 3u) || stride * rows != mode.frame_bytes ||
        (nv12 && session.transport_ == CaptureTransport::UsbDmaChannels))
      throw std::system_error(ENOTSUP, std::generic_category(),
                              "USB writer treatment does not support the selected pixel layout");
    check_usb(usb_video_inspect(opened(), &mode), "match selected UVC descriptors");
    if (mode.version != selected.version || mode.control != selected.control ||
        mode.stream != selected.stream || mode.endpoint != selected.endpoint ||
        mode.max_packet != selected.max_packet || mode.format_index != selected.format_index ||
        mode.frame_index != selected.frame_index ||
        mode.input_status_unit != selected.input_status_unit)
      throw std::system_error(ENOTSUP, std::generic_category(),
                              "selected USB video function changed before admission");
    const auto fastest = usb_video_interval(&mode, 0, 1);
    if (!fastest || mode.interval < fastest)
      throw std::system_error(ENOTSUP, std::generic_category(),
                              "selected cadence exceeds the source capability");
    mode.interval = usb_video_interval(&mode, session.applied_rate_.numerator,
                                       session.applied_rate_.denominator);
    if (mode.interval != selected.interval)
      throw std::system_error(ENOTSUP, std::generic_category(),
                              "selected USB video interval changed before admission");
    session.source_rate_.store(usb_video_rate(fastest));
    function = {session.fd_, mode.control, mode.stream};
    if (session.transport_ == CaptureTransport::UsbVramDma) {
      if (session.config.query_usb_input && !mode.input_status_unit)
        throw std::system_error(ENOTSUP, std::generic_category(),
                                "USB DMA input-status protocol is unavailable");
      verify_mode(mode.interval, false);
      function.kernel_session = true;
      vram = std::make_unique<capture_internal::UsbVramSession>(
          session.config.cuda_device_index, mode, stride, session.config.capture_windows,
          session.config.independent_windows, session.config.reserve_conversion,
          session.bottom_up_);
      session.usb_locked_bytes_ = vram->locked_bytes();
      session.usb_request_bytes_.store(USB_VRAM_CHUNK);
      session.usb_persistent_.store(true);
      return;
    }
    frame_count = session.slots_.size();
    frames = std::make_unique<Frame[]>(frame_count);
    storage->frames = std::make_unique<capture_internal::UsbFrameStorage[]>(frame_count);
    CUcontext ctx{};
    if (cuCtxGetCurrent(&ctx) != CUDA_SUCCESS || !ctx)
      throw std::runtime_error("USB capture CUDA context unavailable");
    for (unsigned i = 0; i < lanes; ++i) {
      std::size_t first, last;
      usb_writer_band(rows, stride, i, &first, &last);
      bands[i] = {first, last - first};
    }
    for (std::size_t i = 0; i < frame_count; ++i)
      storage->frames[i].allocate(ctx, execution.device, mode.frame_bytes, gdr());
    pipeline.configure(frame_count, rows, stride,
                       session.transport_ == CaptureTransport::UsbDmaChannels);
    check_usb(usb_capture_create(opened(), &mode, pipeline.sink(), &storage->ring),
              "allocate USB bulk request ring");
    bool persistent = false;
    const auto bytes = usb_capture_storage(storage->ring, &storage->transfer_base, &persistent);
    if (!gdr()) {
      const auto status = cudaHostRegister(storage->transfer_base, bytes, cudaHostRegisterPortable);
      storage->registered = status == cudaSuccess;
      if (!storage->registered && status != cudaErrorInvalidValue &&
          status != cudaErrorNotSupported && status != cudaErrorMemoryAllocation)
        gpu::ensure_cuda_ok(status, "register USB transfer mapping");
      if (!storage->registered)
        static_cast<void>(cudaGetLastError());
    }
    session.frame_pages_.allocate(session.transport_, storage->registered, session.slots_.size(),
                                  session.format_.size_image);
    session.usb_locked_bytes_ = usb_capture_locked_bytes(storage->ring);
    session.usb_request_bytes_.store(static_cast<unsigned>(bytes / USB_CAPTURE_DEPTH));
    session.usb_registered_.store(storage->registered);
    session.usb_persistent_.store(persistent);
    // The three actual threads inherit housekeeping before the readiness thread
    // enters its isolated leaf. Their individual Enter waits for readiness.
    for (unsigned i = 0; i < lanes; ++i)
      workers[i].init(*this, i);
  }

  /// Record sampled completion work and return its monotonic timestamp in nanoseconds, or zero when
  /// disabled.
  std::uint64_t reaped(std::size_t bytes, unsigned outstanding, bool successful, bool copied) {
    if (!sampling_frame && !observing())
      return 0;
    const auto stamp = capture_internal::NowNs();
    if (successful)
      session.config.observe_usb_work(UsbWork::Reaped, stamp, bytes, outstanding);
    if (copied)
      session.config.observe_usb_work(UsbWork::KernelReapCopy, stamp, bytes, outstanding);
    return stamp;
  }

  /// Associate an ordered delivery with its original completion timestamp.
  void delivered(std::uint64_t stamp) { reaped_ns = stamp; }

  /// Claim mapped write ranges when needed and initialize optional per-frame timing for a slot.
  bool acquire(unsigned i) {
    auto& frame = frames[i];
    if (storage->frames[i].mapped) {
      storage->frames[i].read.release_settled();
      if (!storage->frames[i].mapped->try_writers(bands, storage->frames[i].writers))
        return false;
    }
    frame.sample = observing();
    sampling_frame = frame.sample;
    if (frame.sample) {
      frame.first_chunk = frame.last_request = frame.dispatched = 0;
      frame.first_write.fill(0);
      frame.first_settled.fill(0);
      frame.first_store_begin.fill(0);
    }
    return true;
  }

  /// Read the observation decision latched for this frame.
  bool sampled(unsigned i) const { return frames[i].sample; }

  /// Accumulate delivered byte ranges and first and last request times for an observed image.
  void offered(unsigned slot, unsigned, std::size_t, std::size_t bytes) {
    auto& frame = frames[slot];
    if (frame.sample) {
      if (!frame.first_chunk)
        frame.first_chunk = reaped_ns;
      frame.last_request = std::max(frame.last_request, reaped_ns);
      frame.dispatched += bytes;
    }
  }

  /// Account for image validity and admission and retain clock evidence for pending writer
  /// completion.
  void frame_ended(std::optional<unsigned> slot, bool eligible, bool valid, bool admit,
                   const usb_frame_clock& clock) {
    sampling_frame = false;
    if (!valid)
      ++session.Counter(&CaptureStats::usb_corrupt_frames);
    else
      session.Counter(&CaptureStats::bytes_captured)
          .fetch_add(mode.frame_bytes, std::memory_order_relaxed);
    if (slot && frames[*slot].sample) {
      auto& frame = frames[*slot];
      frame.device_clock = clock;
      frame.last_request = std::max(frame.last_request, reaped_ns);
    }
    if (!eligible || !admit) {
      if (reaped_ns && session.config.observe_usb)
        session.config.observe_usb(
            {.last_request_ns = reaped_ns, .corrupt = !valid, .dropped = true});
      ++session.Counter(&CaptureStats::frames_dropped);
      if (valid && admit)
        ++session.Counter(&CaptureStats::active_occupancy_drops);
    }
  }

  /// Receive and publish a direct VRAM image, accounting for corrupt, filtered and displaced
  /// frames.
  void receive_vram() {
    const bool sample = observing();
    const auto& proof = session.config.camera.proof;
    auto frame = vram->receive(session.producer_stop_.get_token(), session.stop_event_fd_.get(),
                               proof ? &*proof : nullptr, sample ? &session.config : nullptr);
    auto& observed = frame.observation;
    if (session.stop_requested_.load(std::memory_order_acquire))
      return;
    if (observed.discarded) {
      session.Counter(&CaptureStats::usb_corrupt_frames) += observed.discarded;
      session.Counter(&CaptureStats::frames_dropped) += observed.discarded;
    }
    if (observed.corrupt) {
      ++session.Counter(&CaptureStats::usb_corrupt_frames);
      ++session.Counter(&CaptureStats::frames_dropped);
      if (sample)
        session.config.observe_usb(observed);
      return;
    }
    const auto count = session.slots_.size();
    std::optional<unsigned> slot;
    for (unsigned i = 0; frame.image && i < count; ++i)
      if (session.slots_.writable(i)) {
        slot = i;
        break;
      }
    observed.arrival = session.slots_.record_arrival(
        slot, observed.ready_ns, session.config.arrival, observed.first_chunk_ns);
    session.Counter(&CaptureStats::bytes_captured) += observed.dispatched_bytes;
    const auto admit = session.rate_limit_.admit();
    std::optional<unsigned> replaced;
    auto outcome = SlotPool::Publication::Occupied;
    if (admit && slot) {
      std::unique_lock lock(session.filled_mutex_, std::try_to_lock);
      if (session.shutdown_.load(std::memory_order_acquire))
        return;
      if (lock.owns_lock()) {
        if (proof && !proof->current())
          throw std::runtime_error("camera DMA admission withdrawn before publication");
        const auto accepted = session.slots_.publish(
            *slot, 0, false,
            [&] { return reinterpret_cast<const std::uint8_t*>(frame.image.address); },
            [&](unsigned displaced) {
              replaced = displaced;
              return Status::Ok();
            });
        if (!accepted.status.ok())
          throw std::runtime_error(accepted.status.message);
        if (Publishes(accepted.outcome)) {
          session.slots_[*slot].retained = std::move(frame.image);
          session.slots_[*slot].conversion = std::move(frame.conversion);
        }
        outcome = accepted.outcome;
      }
    }
    if (admit)
      published(outcome);
    if (replaced)
      session.slots_.observe_replacement(session.config.observe_replacement, *replaced, *slot);
    if (sample) {
      observed.dropped = !publications.pending();
      session.config.observe_usb(observed);
    }
  }

  /// Query and normalize the HDMI signal, distinguishing an absent input from unsupported timing.
  Status verify_input() {
    const auto hex = [](std::span<const std::uint8_t> bytes) {
      std::string result;
      for (auto byte : bytes)
        result += std::format("{:02x}", byte);
      return result;
    };
    const auto original = opened();
    auto trace = [&](int fd, unsigned long operation, void* argument) {
      const auto result = original.ioctl ? original.ioctl(original.context, fd, operation, argument)
                                         : ::ioctl(fd, operation, argument);
      const auto error = result < 0 ? errno : 0;
      if (operation == USBDEVFS_CONTROL)
        common::logging::observe("capture", spdlog::level::debug, [&](auto& log) {
          const auto& query = *static_cast<usbdevfs_ctrltransfer*>(argument);
          const auto bytes = std::min<std::size_t>(64, result < 0 ? 0 : result);
          log.debug(
              R"({{"event":"capture.usb.input_query","request":{},"selector":{},"unit":{},"requested_bytes":{},"returned_bytes":{},"error":{},"payload":"{}"}})",
              query.bRequest, query.wValue >> 8, query.wIndex >> 8, query.wLength, result, error,
              hex({static_cast<const std::uint8_t*>(query.data), bytes}));
        });
      errno = error;
      return result;
    };
    const usb_file observed{
      original.fd, &trace, [](void* context, int fd, unsigned long operation, void* argument) {
        return (*static_cast<decltype(trace)*>(context))(fd, operation, argument);
      }};
    usb_video_input_status input{};
    auto error = usb_video_read_input_status(observed, &mode, &input);
    common::logging::observe("capture", spdlog::level::debug, [&](auto& log) {
      log.debug(
          R"({{"event":"capture.usb.input_status","unit":{},"error":{},"cable":{},"stable":{},"raw_timing":"{}"}})",
          mode.input_status_unit, error, input.cable, input.stable, hex(input.timing));
    });
    if (error)
      return capture_internal::MakeErrnoStatus(StatusCode::kUnsupported,
                                               "USB DMA HDMI status query", error);
    usb_video_input_timing timing{};
    error = usb_video_decode_input_timing(&input, &timing);
    if (error == ENOLINK)
      return {StatusCode::kNoDevice, "USB DMA input has no active HDMI signal",
              PhysicalAbsence::HdmiSignal};
    if (error)
      return capture_internal::MakeErrnoStatus(StatusCode::kUnsupported, "USB DMA HDMI timing",
                                               error);
    auto& config = session.config;
    config.hdmi_mode =
        std::format("rtice:{}x{}:{}/{}:{}", timing.width, timing.height, timing.rate_numerator,
                    timing.rate_denominator, timing.mode_flags);
    {
      std::lock_guard lock(session.filled_mutex_);
      config.input_timing = {timing.width, timing.height,
                             SourceRate::from(timing.rate_numerator, timing.rate_denominator)};
      config.active_hdmi = true;
    }
    return Status::Ok();
  }

  /// Commit the exact input mode and activate DMA or wait for writers before submitting the bulk
  /// ring.
  Status activate() {
    if (vram) {
      if (session.config.query_usb_input) {
        const auto input = verify_input();
        if (!input.ok())
          return input;
      }
      verify_mode(mode.interval, true);
      vram->start(std::move(session.producer_session_), mode);
      verify_mode(mode.interval, true, true);
      set_actual_rate();
      session.streaming_.store(true, std::memory_order_release);
      return Status::Ok();
    }
    check_usb(usb_video_commit(opened(), &mode), "probe and commit exact USB video mode");
    set_actual_rate();
    enabled.store(true, std::memory_order_release);
    enabled.notify_all();
    for (auto& worker : workers) {
      worker.started.wait(false, std::memory_order_acquire);
      if (worker.startup_failure)
        std::rethrow_exception(worker.startup_failure);
      if (worker.failed.load(std::memory_order_acquire))
        throw std::runtime_error(worker.error);
    }
    submitted = true;
    check_usb(usb_capture_start(storage->ring, mode.payload_bytes), "submit USB bulk request ring");
    session.streaming_.store(true, std::memory_order_release);
    return Status::Ok();
  }

  /// Publish the committed USB frequency and configure any remaining ingress limit.
  void set_actual_rate() {
    const auto actual = usb_video_rate(mode.interval);
    session.negotiated_rate_.store(actual);
    const auto cap = session.applied_rate_;
    session.rate_limit_.configure(usb_video_ticks(cap) == mode.interval ? SourceRate{} : cap,
                                  actual);
  }

  /// Renegotiate a changed rate on the active route and notify observers after admission.
  void change_rate(SourceRate cap) {
    if (vram) {
      const auto interval = usb_video_interval(&mode, cap.numerator, cap.denominator);
      if (interval != mode.interval) {
        verify_mode(interval, true, true);
        mode.interval = interval;
        vram->change_rate(mode);
      }
    } else {
      const auto error =
          pipeline.change_rate(storage->ring, opened(), mode, cap.numerator, cap.denominator, [&] {
            for (auto& worker : workers)
              if (worker.failed.load(std::memory_order_acquire))
                throw std::runtime_error(worker.error);
            return !session.stop_requested_.load(std::memory_order_acquire);
          });
      if (error == ECANCELED && session.stop_requested_.load(std::memory_order_acquire))
        return;
      check_usb(error, "change and verify running UVC cadence");
    }
    session.applied_rate_ = cap;
    set_actual_rate();
    if (session.config.observe_admission)
      session.config.observe_admission(session.snapshot_format());
    session.NotifyState();
  }

  /// Release mapped writer ranges and report completed frame timing after all submitted work has
  /// settled.
  void writers_settled(unsigned i, bool complete) {
    auto& frame = frames[i];
    if (storage->frames[i].mapped)
      storage->frames[i].writers = {};
    if (!complete)
      return;
    if (frame.sample && session.config.observe_usb) {
      std::uint64_t first = UINT64_MAX, settled = UINT64_MAX;
      for (auto stamp : frame.first_write)
        if (stamp)
          first = std::min(first, stamp);
      for (auto stamp : frame.first_settled)
        if (stamp)
          settled = std::min(settled, stamp);
      auto& clock = frame.device_clock;
      UsbFrameObservation receipt{frame.first_chunk,  first == UINT64_MAX ? 0 : first,
                                  frame.last_request, capture_internal::NowNs(),
                                  frame.dispatched,   settled == UINT64_MAX ? 0 : settled};
      if (storage->frames[i].mapped && first != UINT64_MAX) {
        const auto earliest = std::ranges::find(frame.first_write, first);
        receipt.first_mapped_store_begin_ns =
            frame.first_store_begin[earliest - frame.first_write.begin()];
      }
      if (clock.has_pts)
        receipt.device_pts = clock.pts;
      if (clock.has_scr) {
        receipt.device_scr = clock.source_clock;
        receipt.device_sof = clock.sof;
      }
      receipt.arrival = session.slots_.arrival(i);
      session.config.observe_usb(receipt);
    }
  }

  /// Borrow the device allocation or establish a mapped read before returning its device address.
  const std::uint8_t* frame_pixels(unsigned i) {
    auto& pixels = storage->frames[i];
    if (!pixels.mapped)
      return reinterpret_cast<const std::uint8_t*>(pixels.allocation.data());
    pixels.read = pixels.mapped->borrow();
    return reinterpret_cast<const std::uint8_t*>(pixels.read.device_data());
  }

  /// Account the slot outcome and defer consumer notification until the drain completes.
  void published(SlotPool::Publication outcome) {
    publications.account(outcome, session.transport_);
  }

  /// Service one direct receive or ring drain and signal at most one publication wakeup.
  int drain() {
    if (vram)
      receive_vram();
    else if (int error = pipeline.drain(storage->ring))
      return error;
    publications.finish([&] { session.NotifyFilledFramePublished(); });
    return 0;
  }

  /// End input, cancel requests and join and settle writers, preserving retirement errors.
  Status stop() {
    if (vram) {
      session.producer_session_.reset();
      auto status = vram->stop();
      session.streaming_.store(false, std::memory_order_release);
      storage->kernel_settled = status.ok();
      return status;
    }
    pipeline.close_input();
    stopping.store(true, std::memory_order_release);
    enabled.store(true, std::memory_order_release);
    enabled.notify_all();
    Status failure{};
    if (submitted) {
      int result = usb_capture_cancel(storage->ring);
      storage->kernel_settled = result == 0;
      if (result)
        failure = capture_internal::MakeErrnoStatus(StatusCode::kInternalError,
                                                    "cancel USB bulk capture", result);
    } else
      storage->kernel_settled = true;
    for (auto& worker : workers) {
      if (worker.thread.joinable())
        worker.thread.join();
      if (!worker.retirement_error.empty() && failure.ok())
        failure = {StatusCode::kInternalError, worker.retirement_error};
      usb_writer_destroy(std::exchange(worker.queue, nullptr));
    }
    capture_internal::RetainFirstError(failure, storage->settle_writers(session.frame_pages_));
    session.streaming_.store(false);
    return failure;
  }
};

Status CaptureSession::Impl::PrepareUsb(const gpu::DeviceExecution& execution) {
  usb_ = std::make_shared<Usb>(*this, execution);
  usb_->prepare();
  return {};
}

int CaptureSession::Impl::UsbFd() const {
  return usb_->file.get();
}

sys::CaptureUsbFunction CaptureSession::Impl::UsbFunction() const {
  return usb_->function;
}

Status CaptureSession::Impl::StartUsb() {
  return usb_->activate();
}

CaptureSession::Impl::CaptureLoopResult CaptureSession::Impl::UsbLoop() {
  while (!stop_requested_.load(std::memory_order_acquire)) {
    for (auto& w : usb_->workers)
      if (w.failed.load(std::memory_order_acquire))
        throw std::runtime_error(w.error);
    if (returns_pending_.exchange(false, std::memory_order_acq_rel))
      common::io::drain_event_fd(completion_event_fd_.get());
    const auto cap = requested_rate_.load();
    if (cap != applied_rate_) {
      usb_->change_rate(cap);
      if (stop_requested_.load(std::memory_order_acquire))
        return StopRequestedResult();
    }
    if (int error = usb_->drain())
      return {error == ENODEV ? CaptureStopKind::kCameraHangup : CaptureStopKind::kCameraError,
              capture_internal::MakeErrnoStatus(StatusCode::kInternalError,
                                                "reap or submit USB bulk capture", error),
              CaptureTeardownDisposition::kNoStreamOrDeviceLost};
  }
  return StopRequestedResult();
}

Status CaptureSession::Impl::StopUsb() {
  return usb_->stop();
}

Status CaptureSession::Impl::ReleaseUsb(bool last_close_owned) {
  auto result = capture_internal::UsbCaptureStorage::retire(
      usb_->storage, usb_->opened(), usb_->function, last_close_owned, slots_);
  usb_.reset();
  return result;
}

void CaptureSession::Impl::RetainUsbCudaFailure(cudaError_t cause, std::string message) {
  usb_->storage->remember_cuda_failure(cause);
  RetainFirstFailure(active_identity(), {StatusCode::kCudaError, std::move(message)});
}

void CaptureSession::Impl::QuarantinePixels(std::uint32_t slot, cudaError_t failure) noexcept {
  if (usb_ && usb_->vram)
    usb_->vram->quarantine(failure);
  else if (usb_)
    usb_->storage->remember_cuda_failure(failure);
  else
    frame_pages_.quarantine(slot, failure);
}

cudaError_t CaptureSession::Impl::wait_for_pixels(const FilledCaptureSlotLease& lease,
                                                  cudaStream_t downstream) const noexcept {
  std::lock_guard lock(filled_mutex_);
  auto* slot = FindLeaseSlot(lease);
  if (!slot || slot->sequence() != lease.sequence())
    return cudaErrorInvalidValue;
  return usb_ && !usb_->vram ? usb_->storage->frames[slot->index()].wait_for_pixels(downstream)
                             : cudaSuccess;
}
}  // namespace mmltk::backend::media::capture
