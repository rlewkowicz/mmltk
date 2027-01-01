#include "usb_vram_session.h"
#include "detail/usb_video.h"
#include "session/capture_slot_pool.h"
#include "backend/imaging/raster/image_operations.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include "frameworks/gpu/cuda/cuda_priority.h"
#include "frameworks/gpu/memory/device_dma_session.h"
#include "frameworks/gpu/memory/pinned_host_buffer.h"
#include <algorithm>
#include <array>
#include <cerrno>
#include <linux/videodev2.h>
#include <optional>
#include "common/io/poll.h"
#include <stdexcept>
#include <system_error>
#include <sys/ioctl.h>
#include <utility>
#include <spdlog/spdlog.h>
import mmltk.common.logging.mmltk_logging;

namespace mmltk::backend::media::capture::capture_internal {
/// Device storage and visibility operations used by the kernel USB producer.
namespace gpu = frameworks::gpu;

namespace {
static_assert(USB_VRAM_SLOT_BYTES == gpu::kDmaSlotBytes && USB_VRAM_SLOTS == gpu::kDmaSlots &&
              USB_VRAM_DEPTH == USB_CAPTURE_DEPTH);

/// Retry an interrupted producer ioctl and throw a system error on failure.
void command(int fd, unsigned long operation, void* data, const char* name) {
  int status;
  do {
    status = ::ioctl(fd, operation, data);
  } while (status < 0 && errno == EINTR);
  if (status)
    throw std::system_error(errno, std::generic_category(), name);
}

/// Wait for completion, returning false on stop and throwing on revocation or disconnection.
bool wait_for(int fd, int stop, int revoke) {
  pollfd events[] = {{fd, POLLIN, 0}, {stop, POLLIN, 0}, {revoke, POLLIN, 0}};
  const int status = mmltk::common::io::poll_descriptors(events);
  if (status < 0)
    throw std::system_error(errno, std::generic_category(), "USB DMA completion wait");
  if (events[2].revents)
    throw std::runtime_error("USB DMA verification revoked");
  if (events[1].revents)
    return false;
  if (events[0].revents != POLLIN)
    throw std::runtime_error("USB DMA stream disconnected");
  return true;
}
}  // namespace

/// Retains the DMA reservation, producer handle and assembly resources through physical retirement.
struct UsbVramSession::State {
  /// Borrowed application pool granting exclusive capture windows.
  gpu::DeviceDmaPool* pool{};
  /// Reserves capture and optional conversion capacity for the session.
  std::optional<gpu::DeviceDmaPool::CaptureReservation> reservation;
  /// Makes device writes visible to CUDA before header parsing and compaction.
  std::optional<gpu::DmaVisibility> visibility;
  /// Owned kernel producer session used to negotiate, submit and drain requests.
  common::io::ScopedFd producer;
  /// Resident pinned control storage for transferring the frame ledger.
  std::unique_ptr<gpu::PinnedHostBuffer> host;
  /// Device allocation for the assembly ledger and chunk descriptors.
  UsbFrameAssembly* device{};
  /// Maximum safe block count selected for compaction on the current device.
  unsigned assembly_blocks{};
  /// High-priority stream ordering device assembly and optional row normalization.
  cudaStream_t stream{};
  /// Optional pair of CUDA events used to measure compaction time.
  std::array<cudaEvent_t, 2> timing{};
  /// Prior completion timestamp in nanoseconds for measuring the gap between submissions.
  std::uint64_t previous_reap{};
  /// Layout, alignment and producer identity supplied for each capture reservation.
  gpu::DmaRequest request{};
  /// Current publishable image grant retained until publication or cancellation settlement.
  gpu::DeviceDmaPool::Lease writing;
  /// Private destination reserved for continued acquisition when publishable slots are occupied.
  gpu::DeviceDmaPool::Lease drain_writer;
  /// Submitted access to the private drain window, reused until shutdown.
  std::optional<gpu::DmaAccess> drain_access;
  /// Negotiated maximum UVC payload size in bytes.
  unsigned maximum{};
  /// Sequence assigned to the next submitted USB batch.
  std::uint64_t next{};
  /// Last observed frame identifier bit, negative until a frame boundary is known.
  int last_fid = -1;
  /// Tracks whether the kernel producer requires a stop command.
  bool armed{};
  /// Marks a publishable write requiring completion even on cancellation.
  bool submitted{};
  /// Carries unresolved framing loss into the next parser invocation.
  bool boundary_lost{};
  /// Requests a companion conversion grant, mandatory for NV12.
  bool conversion{};
  /// Requests in-place row inversion for bottom-up packed input.
  bool bottom_up{};
  /// Limits detailed rejected-request diagnostics within the configured mode.
  bool inspected_rejection{};
  /// Per-chunk ingress timestamps in nanoseconds for sampled frames.
  std::array<std::uint64_t, UsbFrameLedger::capacity> ingress{};

  /// Starts kernel acquisition and rejects payloads that are zero, exceed 64 MiB, lack chunk
  /// alignment or cannot fit the frame in its slot.
  void configure(usb_video_mode& mode) {
    usb_vram_mode info{.dmabuf_fd = pool->registration_fd(),
                       .interval = mode.interval,
                       .frame_bytes = mode.frame_bytes,
                       .payload_bytes = 0,
                       .format = mode.format_index,
                       .frame = mode.frame_index,
                       .endpoint = mode.endpoint,
                       .reserved = 0};
    command(producer.get(), USB_VRAM_START, &info, "negotiate USB VRAM UVC 1.00");
    armed = true;
    maximum = mode.payload_bytes = info.payload_bytes;
    if (!maximum || maximum % USB_VRAM_CHUNK || maximum > (1U << 26))
      throw std::runtime_error("USB DMA requires aligned bulk UVC payloads");
    if (!usb_vram_frame_fits(mode.frame_bytes))
      throw std::runtime_error("USB frame, headers and transfer alignment exceed one source slot");
    last_fid = -1;
    boundary_lost = false;
    inspected_rejection = false;
  }

  /// Stop an armed producer and clear its armed flag after the kernel acknowledges retirement.
  void drain() {
    if (!armed)
      return;
    command(producer.get(), USB_VRAM_STOP, nullptr, "drain USB VRAM requests");
    armed = false;
  }
};

UsbVramSession::UsbVramSession(int device, const usb_video_mode& mode, std::uint32_t pitch,
                               std::uint32_t windows, std::uint32_t independent, bool conversion,
                               bool bottom_up)
    : state_(std::make_shared<State>()) {
  auto& s = *state_;
  if (mode.version != 0x0100 || mode.control != 0 || mode.stream != 1 || !(mode.endpoint & 0x80) ||
      (mode.max_packet != 512 && mode.max_packet != 1024) ||
      (mode.fourcc != V4L2_PIX_FMT_BGR24 && mode.fourcc != V4L2_PIX_FMT_NV12) ||
      !usb_vram_frame_fits(mode.frame_bytes))
    throw std::runtime_error(
        "USB DMA requires reviewed UVC 1.00 bulk video and in-slot header capacity");
  failure_pool_ = s.pool = gpu::DeviceDmaSession::Application().Find(device);
  if (!s.pool || !s.pool->current_context() ||
      s.pool->Recheck().state != gpu::DmaState::CheckPending ||
      s.pool->backing().kind != gpu::SourceBacking::ExporterDmaBuf)
    throw std::runtime_error("USB DMA exporter or current GPU context unavailable");
  static_cast<void>(gpu::live_dma_producer(gpu::DmaRoute::Usb));
  s.visibility.emplace(device);
  const bool nv12 = mode.fourcc == V4L2_PIX_FMT_NV12;
  if (bottom_up && nv12)
    throw std::invalid_argument("bottom-up USB DMA requires packed BGR");
  s.bottom_up = bottom_up;
  s.conversion = conversion || nv12;
  // Keep the ordinary spare outside capture. Packed sources use their
  // former conversion window for private reception, rather than charging
  // it to retained consumers.
  s.reservation.emplace(s.pool->ReserveCapture(windows, independent, 1U + unsigned(s.conversion)));
  s.request = {
    .key = {.generation = 1, .useful_bytes = mode.frame_bytes},
    .view = {{nv12 ? gpu::SourceLayout::Nv12 : gpu::SourceLayout::Packed,
              nv12 ? gpu::SourceChannels::Yuv : gpu::SourceChannels::Bgr, gpu::SourceElement::U8,
              mode.width, mode.height, pitch, nv12 ? pitch * mode.height : 0U},
             0,
             mode.frame_bytes},
    .padded_bytes = gpu::kDmaSlotBytes,
    .alignment = USB_VRAM_CHUNK,
    .producer = gpu::DmaProducer::Capture};
  if (!s.request.valid())
    throw std::runtime_error("USB DMA selected layout outside fixed grant");
  s.host = gpu::PinnedHostBuffer::ForCurrentDevice();
  s.host->ensure_bytes(sizeof(UsbFrameLedger));
  s.host->lock_resident_pages();
  try {
    gpu::ensure_cuda_ok(
        gpu::cuda_stream_create_with_highest_priority(&s.stream, cudaStreamNonBlocking),
        "USB DMA assembly stream");
    gpu::ensure_cuda_ok(cudaMalloc(reinterpret_cast<void**>(&s.device), sizeof(UsbFrameAssembly)),
                        "USB DMA assembly metadata");
    gpu::ensure_cuda_ok(usb_frame_compaction_blocks(&s.assembly_blocks),
                        "USB DMA assembly launch geometry");
    s.request.producer_epoch = s.pool->BeginProducer();
    s.drain_writer = s.pool->Reserve(s.request);
    if (!s.drain_writer)
      throw std::runtime_error("USB DMA cannot reserve its private receive window");
  } catch (...) {
    static_cast<void>(stop());
    throw;
  }
}

UsbVramSession::~UsbVramSession() noexcept {
  static_cast<void>(stop());
}

std::size_t UsbVramSession::locked_bytes() const noexcept {
  return state_->host->capacity_bytes();
}

void UsbVramSession::start(common::io::ScopedFd session, usb_video_mode& mode) {
  state_->producer = std::move(session);
  state_->configure(mode);
}

void UsbVramSession::change_rate(usb_video_mode& mode) {
  state_->drain();
  state_->configure(mode);
}

UsbVramSession::Frame UsbVramSession::receive(std::stop_token stop, int stop_fd,
                                              const gpu::CaptureDmaProof* proof,
                                              const CaptureConfig* observing) {
  auto& s = *state_;
  auto& pool = *s.pool;
  const auto check = [&pool, proof] {
    if (!pool.available())
      throw std::runtime_error("USB DMA exporter revoked");
    if (proof && !proof->current())
      throw std::runtime_error("camera DMA admission withdrawn");
  };
  auto& ledger = *static_cast<UsbFrameLedger*>(s.host->data());
  ledger = {};
  ledger.expected = s.request.key.useful_bytes;
  ledger.maximum = s.maximum;
  ledger.diagnose = common::logging::enabled(spdlog::level::debug);
  ledger.previous = s.last_fid;
  ledger.boundary_lost = s.boundary_lost;
  s.request.key.sample = s.next;
  Frame frame{};
  if (stop.stop_requested())
    return {};
  check();
  const bool publishable =
      pool.ReserveCaptureFrame(s.request, s.writing, s.conversion ? &frame.conversion : nullptr);
  std::optional<gpu::DmaAccess> access;
  if (publishable) {
    access = s.writing.TrySubmitDeferred();
    if (!access)
      throw std::logic_error("USB DMA writer lost reserved completion capacity");
    s.submitted = true;
  } else {
    // Never queue behind a reader. USB and assembly finish on this worker
    // before it reuses this unpublished address for another complete frame.
    check();
    if (!s.drain_access)
      s.drain_access = s.drain_writer.Submit();
    access = s.drain_access;
  }
  auto& observation = frame.observation;
  if (!observing)
    s.previous_reap = 0;
  else {
    observation.assembly_timed = true;
    for (auto& event : s.timing)
      if (!event && cudaEventCreate(&event) != cudaSuccess)
        observation.assembly_timed = false;
  }
  while (!ledger.eof && (!ledger.bad || ledger.payload)) {
    // Keep only the compacted prefix. The next grant starts after its last
    // occupied word, on a USB request boundary. Even a damaged predecessor
    // cannot leave enough requests here to overrun a complete successor.
    ledger.processed = ledger.count = (ledger.copied + USB_VRAM_CHUNK - 1) / USB_VRAM_CHUNK;
    const auto remaining = ledger.expected - ledger.copied;
    const auto minimum =
        ledger.bad ? 1U : std::max(1U, (remaining + USB_VRAM_CHUNK - 1) / USB_VRAM_CHUNK);
    if (minimum > UsbFrameLedger::capacity - ledger.count)
      throw std::runtime_error("USB packet padding exceeds source capacity");
    const auto until = ledger.count + minimum;
    while (ledger.count < until) {
      usb_vram_batch batch{.sequence = s.next,
                           .offset = access->grant.arena_offset() + ledger.count * USB_VRAM_CHUNK,
                           .count = std::min(USB_VRAM_DEPTH, until - ledger.count),
                           .flags = observing ? USB_VRAM_OBSERVE : 0U,
                           .reserved = 0};
      if (stop.stop_requested())
        return {};
      check();
      if (observing) {
        if (s.previous_reap)
          observation.queue_gap_ns += NowNs() - s.previous_reap;
        ++observation.batches;
        observation.peak_queued = std::max(observation.peak_queued, batch.count);
      }
      command(s.producer.get(), USB_VRAM_QUEUE, &batch, "submit USB VRAM requests");
      if (!wait_for(s.producer.get(), stop_fd, pool.revocation_fd()))
        return {};
      const auto before_reap = observing ? NowNs() : 0U;
      usb_vram_result result{};
      command(s.producer.get(), USB_VRAM_REAP, &result, "retire USB VRAM requests");
      if (observing) {
        s.previous_reap = NowNs();
        observation.reap_ns += s.previous_reap - before_reap;
      }
      if (!matching_usb_completion(batch, result))
        throw std::runtime_error("USB DMA completion sequence gap or stale range");
      for (unsigned i = 0; i < batch.count; ++i) {
        if (result.status[i] || result.actual[i] > USB_VRAM_CHUNK)
          throw std::system_error(result.status[i] ? -result.status[i] : EPROTO,
                                  std::generic_category(), "USB DMA short or failed transfer");
        if (observing) {
          s.ingress[ledger.count] = result.ingress_ns[i];
          observation.last_request_ns = result.ingress_ns[i];
          observing->observe_usb_work(UsbWork::Reaped, result.ingress_ns[i], result.actual[i], 0);
          if (result.actual[i] < USB_VRAM_CHUNK)
            observing->observe_usb_work(UsbWork::WirePadding, result.ingress_ns[i],
                                        USB_VRAM_CHUNK - result.actual[i], 0);
        }
        ledger.actual[ledger.count++] = result.actual[i];
      }
      s.next += batch.count;
    }
    const auto visibility = observing ? NowNs() : 0U;
    s.visibility->AfterCompletion();
    if (observing)
      observation.visibility_ns += NowNs() - visibility;
    const auto prior = ledger.copied;
    const auto discarded = ledger.discarded;
    const auto first = ledger.processed;
    const auto submission = observing ? NowNs() : 0;
    if (observing && !observation.first_write_ns)
      observation.first_write_ns = submission;
    if (observation.assembly_timed && cudaEventRecord(s.timing[0], s.stream) != cudaSuccess)
      observation.assembly_timed = false;
    gpu::ensure_cuda_ok(compact_usb_frame(reinterpret_cast<std::uint8_t*>(access->address),
                                          s.device, &ledger, s.assembly_blocks, s.stream),
                        "USB frame assembly");
    if (observation.assembly_timed && cudaEventRecord(s.timing[1], s.stream) != cudaSuccess)
      observation.assembly_timed = false;
    // The owning worker must observe completion even when CUDA suppresses
    // callbacks after an asynchronous fault. No other thread waits on this stream.
    gpu::ensure_cuda_ok(cudaStreamSynchronize(s.stream), "settle USB frame assembly");
    if (stop.stop_requested())
      return {};
    if (ledger.processed != ledger.count)
      throw std::runtime_error("USB batch exceeded the complete frame boundary");
    if (observing && (!first || discarded != ledger.discarded))
      observation.first_chunk_ns = s.ingress[ledger.start_chunk];
    if (observing) {
      const auto settled = NowNs();
      if (observation.assembly_timed) {
        float ms{};
        if (cudaEventElapsedTime(&ms, s.timing[0], s.timing[1]) != cudaSuccess)
          observation.assembly_timed = false;
        else
          observation.assembly_gpu_ns += static_cast<std::uint64_t>(ms * 1'000'000.0);
      }
      ++observation.rounds;
      observation.assembly_ns += settled - submission;
      if (discarded != ledger.discarded) {
        observation.first_write_ns = submission;
        observation.first_settled_ns = settled;
      } else if (!observation.first_settled_ns)
        observation.first_settled_ns = settled;
      observing->observe_usb_work(UsbWork::LedgerUpload, submission, sizeof(ledger), 0);
      observing->observe_usb_work(UsbWork::LedgerReadback, settled, sizeof(ledger), 0);
      const auto copied = ledger.copied - (discarded == ledger.discarded ? prior : 0U);
      if (copied)
        observing->observe_usb_work(UsbWork::PixelCompaction, settled, copied, 0);
      if (!ledger.bad) {
        unsigned wire{};
        for (auto i = first; i < ledger.count; ++i)
          wire += ledger.actual[i];
        if (discarded == ledger.discarded && wire > copied)
          observing->observe_usb_work(UsbWork::UvcHeaders, settled, wire - copied, 0);
      }
    }
  }
  const auto valid = ledger.complete(ledger.previous);
  s.boundary_lost = ledger.boundary_lost;
  if (ledger.fid >= 0)
    s.last_fid = ledger.fid;
  observation.discarded = ledger.discarded;
  if (!valid) {
    common::logging::observe("capture", spdlog::level::debug, [&](auto& log) {
      if (!s.inspected_rejection && ledger.observed_actual) {
        // Inspect only the first rejected request while its writer still owns the
        // slot. This separate copy distinguishes parser reads from the CUDA copy
        // path; it never participates in admission or the normal payload route.
        s.inspected_rejection = true;
        std::array<std::uint32_t, 3> header{};
        const auto address =
            access->address + std::uint64_t{ledger.observed_chunk} * USB_VRAM_CHUNK;
        const auto copy_status = cudaMemcpy(
            header.data(), reinterpret_cast<const void*>(address),
            std::min<std::size_t>(sizeof(header), ledger.observed_actual), cudaMemcpyDeviceToHost);
        CUdeviceptr base{};
        std::size_t bytes{};
        int ordinal = -1, context_device = -1, ordering = -1;
        unsigned sync{};
        const auto base_status =
            cuPointerGetAttribute(&base, CU_POINTER_ATTRIBUTE_RANGE_START_ADDR, address);
        const auto size_status =
            cuPointerGetAttribute(&bytes, CU_POINTER_ATTRIBUTE_RANGE_SIZE, address);
        const auto ordinal_status =
            cuPointerGetAttribute(&ordinal, CU_POINTER_ATTRIBUTE_DEVICE_ORDINAL, address);
        const auto context_status = cuCtxGetDevice(&context_device);
        const auto sync_status =
            cuPointerGetAttribute(&sync, CU_POINTER_ATTRIBUTE_SYNC_MEMOPS, address);
        const auto ordering_status = cuDeviceGetAttribute(
            &ordering, CU_DEVICE_ATTRIBUTE_GPU_DIRECT_RDMA_WRITES_ORDERING, context_device);
        log.debug(
            R"({{"event":"capture.usb.rejected_mapping","request_sequence":{},"address":{},"range_base":{},"range_bytes":{},"ordinal":{},"context_device":{},"sync_memops":{},"rdma_ordering":{},"copy_status":{},"base_status":{},"size_status":{},"ordinal_status":{},"context_status":{},"sync_status":{},"ordering_status":{},"copy_header_word0":{},"copy_header_word1":{},"copy_header_word2":{}}})",
            s.next, address, base, bytes, ordinal, context_device, sync, ordering,
            static_cast<int>(copy_status), static_cast<int>(base_status),
            static_cast<int>(size_status), static_cast<int>(ordinal_status),
            static_cast<int>(context_status), static_cast<int>(sync_status),
            static_cast<int>(ordering_status), header[0], header[1], header[2]);
      }
      log.debug(
          R"({{"event":"capture.usb.frame_rejected","request_sequence":{},"first_request_ns":{},"last_request_ns":{},"fid":{},"previous_fid":{},"flags":{},"copied_bytes":{},"expected_bytes":{},"payload_bytes":{},"requests":{},"processed":{},"discarded":{},"bad":{},"eof":{},"boundary_lost":{}}})",
          s.next, observation.first_chunk_ns, observation.last_request_ns, ledger.fid,
          ledger.previous, ledger.flags, ledger.copied, ledger.expected, ledger.payload,
          ledger.count, ledger.processed, ledger.discarded, ledger.bad, ledger.eof,
          ledger.boundary_lost);
      log.debug(
          R"({{"event":"capture.usb.rejected_request","request_sequence":{},"grant_offset":{},"maximum_payload":{},"chunk":{},"actual_bytes":{},"header_word0":{},"header_word1":{},"header_word2":{},"nonempty_requests":{}}})",
          s.next, access->grant.arena_offset(), ledger.maximum, ledger.observed_chunk,
          ledger.observed_actual, ledger.observed_header[0], ledger.observed_header[1],
          ledger.observed_header[2],
          std::count_if(ledger.actual, ledger.actual + ledger.count,
                        [](auto actual) { return actual != 0; }));
    });
    if (publishable)
      s.writing.Complete({.original = true, .visible = true});
    s.submitted = false;
    observation.corrupt = observation.dropped = true;
    return frame;
  }
  if (publishable && s.bottom_up) {
    const auto& shape = s.request.view.shape;
    const auto begin = observing ? NowNs() : 0;
    gpu::ensure_cuda_ok(
        static_cast<cudaError_t>(imaging::raster::launch_bgr_vertical_flip_in_place_pitched(
            reinterpret_cast<std::uint8_t*>(access->address), shape.row_bytes, shape.width,
            shape.height, reinterpret_cast<std::uintptr_t>(s.stream))),
        "normalize USB BGR row order");
    // The capture writer still has exclusive custody. Publish only upright pixels.
    gpu::ensure_cuda_ok(cudaStreamSynchronize(s.stream), "settle USB row orientation");
    if (observing) {
      observation.assembly_ns += NowNs() - begin;
      observing->observe_usb_work(UsbWork::DeviceCopy, NowNs(),
                                  std::uint64_t{shape.width} * shape.height * 3, 0);
    }
  }
  observation.dispatched_bytes = ledger.copied;
  observation.ready_ns = NowNs();
  if (observing && ledger.has_pts)
    observation.device_pts = ledger.pts;
  if (observing && ledger.has_scr) {
    observation.device_scr = ledger.scr;
    observation.device_sof = static_cast<std::uint16_t>(ledger.sof);
  }
  check();
  if (!publishable) {
    observation.dropped = true;
    return frame;
  }
  frame.image = {&pool,
                 s.writing.PublishAndRead({.original = true,
                                           .visible = true,
                                           .valid_payload = true,
                                           .initialized_bytes = ledger.copied}),
                 access->address};
  s.submitted = false;
  return frame;
}

void UsbVramSession::quarantine(cudaError_t error) noexcept {
  if (failure_pool_)
    failure_pool_->Quarantine(error);
}

Status UsbVramSession::stop() noexcept {
  if (!state_)
    return {};
  auto& s = *state_;
  try {
    try {
      s.drain();
    } catch (...) {
      // Closing the scoped file invokes the driver's own final drain. No
      // uncertainty about user-space settlement can keep the interface pinned.
      s.producer.reset();
      throw;
    }
    // USB stop joins every original completion. Return the scoped interface
    // even when the independent CUDA consumer later requires quarantine.
    s.producer.reset();
    if (s.stream)
      gpu::ensure_cuda_ok(cudaStreamSynchronize(s.stream), "stop USB DMA assembly");
    if (s.submitted)
      s.writing.Complete(
          {.original = true, .cancellation_requested = true, .cancellation_drained = true});
    if (s.drain_access)
      s.drain_writer.Complete(
          {.original = true, .cancellation_requested = true, .cancellation_drained = true});
    if (s.request.producer_epoch && !s.pool->WithdrawProducer(s.request.producer_epoch))
      throw std::runtime_error("USB DMA producer epoch changed");
    for (auto& event : s.timing)
      if (event)
        static_cast<void>(cudaEventDestroy(event));
    if (s.device)
      gpu::ensure_cuda_ok(cudaFree(s.device), "release USB DMA ledger");
    if (s.stream)
      gpu::ensure_cuda_ok(cudaStreamDestroy(s.stream), "release USB DMA stream");
    gpu::ensure_cuda_driver_ok(s.host->ReleaseSettled(), "release USB DMA control");
    state_.reset();
    return {};
  } catch (const std::exception& error) {
    quarantine(cudaErrorUnknown);
    std::move(retirement_.lease)
        .Install(gpu::TerminalCudaCustody::Share(std::move(state_)), cudaErrorUnknown);
    return {StatusCode::kInternalError, error.what()};
  }
}
}  // namespace mmltk::backend::media::capture::capture_internal
