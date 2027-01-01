#include "file_dma_reader.h"
#include "compiled_slice.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cuda.h>
#include <cuda_runtime_api.h>
#include <exception>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <latch>
#include <linux/io_uring.h>
#include <memory>
#include <mutex>
#include <optional>
#include <poll.h>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <system_error>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <unistd.h>
#include <utility>
#include <vector>
#include "nvme/nvme_vram_uapi.h"
#include "compiled/compiled_block_target.h"
#include "compiled/compiled_format_limits.h"
#include "compiled/compiled_object_manifest.h"
#include "compiled/compiled_tensor_format.h"
#include "compiler/compile_output_options.h"
#include "storage/disk_ring.h"
#include "detail/tensor_integrity.h"
#include "compiled_transfer.h"
#include "common/concurrency/worker_pool.h"
#include "common/io/file_digest.h"
#include "common/io/file_memory.h"
#include "common/io/scoped_fd.h"
#include "common/system/dma_storage.h"
#include "common/system/numa_topology.h"
#include "frameworks/gpu/cuda/cuda_context_scope.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include "frameworks/gpu/cuda/device_execution.h"
#include "frameworks/gpu/image/image_buffer.h"
#include "frameworks/gpu/image/image_geometry.h"
#include "frameworks/gpu/memory/device_dma_pool.h"
#include "frameworks/gpu/memory/dma_backing.h"
#include "frameworks/gpu/memory/dma_capability.h"
#include "frameworks/gpu/memory/pinned_host_buffer.h"

namespace mmltk::backend::data {
namespace {
/// Use device pool grants, context binding and visibility operations from the GPU framework.
namespace gpu = frameworks::gpu;
/// Propagate a failed storage operation with the current system error.
using common::io::errno_error;
/// Keep admitted shard descriptors alive across transfer and settlement.
using common::io::FileHandle;
/// Manage ring and notification descriptor lifetimes with scoped ownership.
using common::io::ScopedFd;
/// Check driver results before accepting CUDA synchronization evidence.
using gpu::ensure_cuda_driver_ok;
/// Group payloads within the compiled tensor verification capacity.
using Wave = detail::IntegrityWave;
/// Bound simultaneous original reads and reserve separate cancellation identities.
constexpr unsigned maximum_depth = NVME_VRAM_DEPTH;

/// Keep a shared failure for one wave before cleanup can trigger secondary revocations.
struct FirstCause {
  /// Serialize outcome updates from independently issuing controllers.
  std::mutex mutex;
  /// Retain the earliest physical error in preference to cancellation.
  std::exception_ptr failure;
  /// Remember whether a later physical failure can supersede the recorded cause.
  bool cancelled{};

  /// Record the first exception, replacing a cancellation if an actual transfer failure follows.
  void record(std::exception_ptr error = std::current_exception()) noexcept {
    bool stopped = false;
    try {
      std::rethrow_exception(error);
    } catch (const ReadCancelled&) {
      stopped = true;
    } catch (...) {
    }
    std::lock_guard lock(mutex);
    if (!failure || (cancelled && !stopped)) {
      failure = std::move(error);
      cancelled = stopped;
    }
  }
};

/// Classify observations using the disk transfer event vocabulary.
using Edge = DiskTransferObservation::Edge;
/// Timestamp queue and completion events on a monotonic timeline.
using Clock = std::chrono::steady_clock;

/// Bind one physical read to a shard, target range and originating logical draw.
struct Operation final {
  /// Identify the selected member containing the source bytes.
  unsigned shard{};
  /// Locate the first requested byte in the storage member.
  std::uint64_t offset{};
  /// Locate the first byte within registered destination memory.
  std::uint32_t destination{};
  /// Give the transfer length in bytes.
  std::uint32_t size{};
  /// Select the registered buffer index used by this operation.
  std::uint32_t registration{};
  /// Identify the logical request that produced the chunk.
  std::uint32_t draw{};
  /// Locate the chunk relative to its complete padded payload in bytes.
  std::uint32_t relative{};

  /// Send the observer this operation's timing, result and request correlation data.
  void stamp(const DiskTransferObservation& observer, Edge edge, Clock::time_point at,
             int result = 0, bool cancel = false, std::uint64_t user_data = 0) const noexcept {
    observer.timing(observer.context, {.edge = edge,
                                       .at = at,
                                       .draw = draw,
                                       .offset = relative,
                                       .bytes = size,
                                       .result = result,
                                       .shard = shard,
                                       .file_offset = offset,
                                       .user_data = user_data,
                                       .cancellation = cancel});
  }
};

/// Mark a group of requests that never reached storage with one observation time.
void unsubmitted(std::span<const Operation> operations,
                 const DiskTransferObservation& observer) noexcept {
  if (!observer.timing || operations.empty())
    return;
  const auto at = Clock::now();
  for (const auto& op : operations)
    op.stamp(observer, Edge::Unsubmitted, at);
}

/// Own a mapped region of the kernel's asynchronous I/O ring.
struct Mapping final {
  /// Remember the base of the mapped control or entry storage.
  void* address = MAP_FAILED;
  /// Keep the mapped byte count for complete unmapping.
  std::size_t size{};

  /// Establish the requested shared ring view or fail on a mapping error.
  void map(int fd, std::size_t bytes, off_t offset) {
    size = bytes;
    address = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, offset);
    if (address == MAP_FAILED)
      throw errno_error("map tensor io_uring");
  }

  /// Interpret a known byte offset within the mapped ring as the requested pointer type.
  template <typename T = unsigned>
  T* at(unsigned offset) const noexcept {
    return reinterpret_cast<T*>(static_cast<char*>(address) + offset);
  }

  /// Unmap the region if mapping succeeded.
  ~Mapping() {
    if (address != MAP_FAILED)
      ::munmap(address, size);
  }
};

// One issuer, one reaper. Submit up to depth fixed reads, leaving room for
// a distinct cancellation for each of them and both sets of CQEs.
}  // namespace

namespace detail {
/// Serve one issuer and reaper with space for a cancellation and completion per original read.
class DiskRing final {
public:
  /// Create a bounded ring and register the supplied files and destination backing.
  DiskRing(std::span<const FileHandle> files, int arena, unsigned depth) {
    fd_.reset(static_cast<int>(::syscall(SYS_io_uring_setup, 2U * depth, &p_)));
    if (fd_.get() < 0 || wake_.get() < 0)
      throw errno_error("create tensor io_uring");
    if (!(p_.features & IORING_FEAT_SINGLE_MMAP) || !(p_.features & IORING_FEAT_NODROP) ||
        p_.flags & IORING_SETUP_IOPOLL || p_.sq_entries < depth * 2 || p_.cq_entries < depth * 2)
      throw std::runtime_error("unsupported tensor completion ring");
    control_.map(fd_.get(),
                 std::max(p_.sq_off.array + p_.sq_entries * sizeof(unsigned),
                          p_.cq_off.cqes + p_.cq_entries * sizeof(io_uring_cqe)),
                 IORING_OFF_SQ_RING);
    entries_.map(fd_.get(), p_.sq_entries * sizeof(io_uring_sqe), IORING_OFF_SQES);
    io_uring_rsrc_register sparse{};
    sparse.nr = static_cast<unsigned>(files.size());
    sparse.flags = IORING_RSRC_REGISTER_SPARSE;
    if (::syscall(SYS_io_uring_register, fd_.get(), IORING_REGISTER_BUFFERS2, &sparse,
                  sizeof(sparse)))
      throw errno_error("allocate tensor registration table");
    std::array<io_uring_regbuf_desc, kMaxTensorShards> descriptors{};
    for (unsigned i = 0; i < sparse.nr; ++i) {
      descriptors[i].type = IO_REGBUF_TYPE_DMABUF;
      descriptors[i].dmabuf_fd = arena;
      descriptors[i].target_fd = files[i].get();
    }
    io_uring_rsrc_update2 update{};
    update.nr = sparse.nr;
    update.flags = IORING_RSRC_UPDATE_EXTENDED;
    update.data = reinterpret_cast<std::uintptr_t>(descriptors.data());
    const auto count = ::syscall(SYS_io_uring_register, fd_.get(), IORING_REGISTER_BUFFERS_UPDATE,
                                 &update, sizeof(update));
    if (count < 0)
      throw errno_error("register tensor file and DMA-BUF pairs");
    if (static_cast<unsigned>(count) != sparse.nr)
      throw std::runtime_error(
          std::format("incomplete tensor DMA-BUF registration: {} of {}", count, sparse.nr));
  }

  /// Report whether every submitted physical operation is known to have retired.
  [[nodiscard]] bool settled() const noexcept { return settled_; }

  /// Submit a bounded group and reap original and cancellation results, propagating incomplete
  /// reads and stop requests.
  void run(std::span<const FileHandle> files, std::span<const Operation> ops, TensorRead& result,
           std::stop_token stop, const DiskTransferObservation& observation, int receipt,
           FirstCause& cause) {
    eventfd_t stale{};
    while (::eventfd_read(wake_.get(), &stale) < 0 && errno == EINTR) {
    }
    std::stop_callback interrupt(stop, [this]() noexcept {
      while (::eventfd_write(wake_.get(), 1) < 0 && errno == EINTR) {
      }
    });
    if (stop.stop_requested()) {
      unsubmitted(ops, observation);
      throw ReadCancelled();
    }
    const auto count = static_cast<unsigned>(ops.size());
    std::uint64_t originals = (1ULL << count) - 1, cancellations = 0;
    for (unsigned i = 0; i < count; ++i) {
      auto& entry = next();
      const auto& op = ops[i];
      entry.opcode = IORING_OP_READ_FIXED;
      entry.fd = files[op.shard].get();
      entry.off = op.offset;
      entry.addr = op.destination;
      entry.len = op.size;
      entry.buf_index = static_cast<__u16>(op.registration);
      entry.user_data = i + 1;
    }
    settled_ = false;
    std::uint64_t pending_reads = 0, pending_cancels = 0;
    const auto prior = result.cancellations;
    bool cancelled = false;
    int failure = 0;
    const auto failed = [&](int error) {
      failure = error;
      cause.record(std::make_exception_ptr(
          std::system_error(error, std::generic_category(), "short or failed tensor DMA read")));
    };
    auto* cqes = control_.at<io_uring_cqe>(p_.cq_off.cqes);
    try {
      flush(originals, pending_reads, false, ops, observation);
      if (observation.report)
        observation.report(observation.context, DiskTransferObservation::Phase::Submitted, count,
                           0);
      while (originals || cancellations) {
        if (!cancelled && (failure || stop.stop_requested())) {
          cancelled = true;
          cancellations = originals;
          for (unsigned i = 0; i < count; ++i)
            if ((cancellations >> i) & 1) {
              auto& entry = next();
              entry.opcode = IORING_OP_ASYNC_CANCEL;
              entry.fd = -1;
              entry.addr = i + 1;
              entry.user_data = i + 1 + maximum_depth;
            }
          const auto submitted = static_cast<unsigned>(std::popcount(cancellations));
          flush(cancellations, pending_cancels, true, ops, observation);
          result.cancellations += submitted;
        }
        auto head = load(p_.cq_off.head);
        const auto tail = load(p_.cq_off.tail);
        if (tail == head) {
          pollfd events[] = {
            {fd_.get(), POLLIN, 0}, {wake_.get(), POLLIN, 0}, {receipt, POLLIN, 0}};
          if (::poll(events, cancelled ? 1 : 3, -1) < 0) {
            if (errno == EINTR)
              continue;
            throw errno_error("wait for tensor completions");
          }
          if (events[2].revents && !failure)
            failed(ENODEV);
          if (events[0].revents & (POLLERR | POLLHUP | POLLNVAL))
            throw std::runtime_error("lost tensor completion ring");
          continue;
        }
        while (head != tail) {
          const auto& cqe = cqes[head++ & (p_.cq_entries - 1)];
          const bool abort = cqe.user_data > maximum_depth;
          const auto id = cqe.user_data - 1 - (abort ? maximum_depth : 0);
          auto& mask = abort ? cancellations : originals;
          if (id >= count || !(mask & (1ULL << id)) || cqe.flags & IORING_CQE_F_MORE) {
            if (observation.timing)
              observation.timing(observation.context, {.edge = Edge::Unmatched,
                                                       .at = Clock::now(),
                                                       .result = cqe.res,
                                                       .user_data = cqe.user_data,
                                                       .cancellation = abort});
            throw std::runtime_error("unrecognized tensor completion");
          }
          mask &= ~(1ULL << id);
          if (observation.timing)
            ops[id].stamp(observation, abort ? Edge::Cancelled : Edge::Original, Clock::now(),
                          cqe.res, abort, cqe.user_data);
          if (!failure && !abort && !(cancelled && cqe.res == -ECANCELED) &&
              cqe.res != static_cast<int>(ops[id].size))
            failed(cqe.res < 0 ? -cqe.res : EIO);
        }
        store(p_.cq_off.head, head);
      }
    } catch (...) {
      if (observation.timing) {
        const auto at = Clock::now();
        const auto unfinished = [&](std::uint64_t outstanding, std::uint64_t pending, bool cancel) {
          DiskTransferObservation::incomplete(outstanding, pending, [&](unsigned id, Edge edge) {
            ops[id].stamp(observation, edge, at, 0, cancel, id + 1 + (cancel ? maximum_depth : 0));
          });
        };
        unfinished(originals, pending_reads, false);
        unfinished(cancellations, pending_cancels, true);
      }
      if (failure)
        throw std::system_error(failure, std::generic_category(),
                                "tensor DMA failed before drainage");
      throw;
    }
    settled_ = true;
    if (observation.report)
      observation.report(observation.context, DiskTransferObservation::Phase::Settled, count,
                         result.cancellations - prior);
    if (failure)
      throw std::system_error(failure, std::generic_category(), "short or failed tensor DMA read");
    if (cancelled || stop.stop_requested())
      throw ReadCancelled();
  }

private:
  /// Read a shared ring control word using acquire ordering.
  [[nodiscard]] unsigned load(unsigned offset) const {
    return std::atomic_ref(*control_.at(offset)).load(std::memory_order_acquire);
  }

  /// Publish a shared ring control word using release ordering.
  void store(unsigned offset, unsigned n) {
    std::atomic_ref(*control_.at(offset)).store(n, std::memory_order_release);
  }

  /// Claim the next circular submission position and clear its entry for reuse.
  io_uring_sqe& next() {
    const auto index = tail_++ & (p_.sq_entries - 1);
    control_.at(p_.sq_off.array)[index] = index;
    auto& entry = entries_.at<io_uring_sqe>(0)[index];
    entry = {};
    return entry;
  }

  /// Publish pending entries and handle interruptions and partial submission until accepted or
  /// failed.
  void flush(std::uint64_t targets, std::uint64_t& pending, bool cancel,
             std::span<const Operation> ops, const DiskTransferObservation& observer) {
    auto count = static_cast<unsigned>(std::popcount(targets));
    if (observer.timing)
      pending = targets;
    store(p_.sq_off.tail, tail_);
    while (count) {
      const auto start = observer.timing ? Clock::now() : Clock::time_point{};
      const auto n = ::syscall(SYS_io_uring_enter, fd_.get(), count, 0, 0, nullptr, 0);
      const auto error = n < 0 ? errno : 0;
      if (observer.timing) {
        const auto result = error ? -error : static_cast<int>(n);
        DiskTransferObservation::attempt(pending, result, [&](unsigned id, Edge edge) {
          ops[id].stamp(observer, edge, start, result, cancel,
                        id + 1 + (cancel ? maximum_depth : 0));
        });
      }
      if (error == EINTR)
        continue;
      if (error)
        throw std::system_error(error, std::generic_category(), "submit tensor DMA requests");
      if (!n || static_cast<unsigned long>(n) > count)
        throw std::runtime_error("lost tensor DMA submissions");
      count -= static_cast<unsigned>(n);
    }
  }

  /// Own the kernel ring descriptor and its fixed registrations.
  ScopedFd fd_;
  /// Wake a blocked ring wait on external cancellation.
  ScopedFd wake_{::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)};
  /// Map the shared queue control fields and completion records.
  Mapping control_;
  /// Map writable submission entries for the issuing thread.
  Mapping entries_;
  /// Retain kernel-provided ring capacities and byte offsets.
  io_uring_params p_{};
  /// Track the next submission sequence before publishing it.
  unsigned tail_{};
  /// Guard physical storage release when completion remains uncertain.
  bool settled_ = true;
};

std::shared_ptr<DiskRing> register_disk_files(std::span<const FileHandle> files,
                                              gpu::DeviceDmaPool& pool, unsigned depth) {
  if (files.empty() || files.size() > kMaxTensorShards || !depth || depth > maximum_depth)
    throw std::invalid_argument("invalid tensor registration dimensions");
  return std::make_shared<DiskRing>(files, pool.registration_fd(), depth);
}
}  // namespace detail

namespace {
/// Size per-controller resources to the device pool's controller limit.
constexpr auto drive_count = gpu::DeviceDmaPool::kControllers;
static_assert(common::system::dma_profile_drive_limit <= drive_count);
/// Use a bounded worker pool to serialize dispatch for a controller.
using Worker = common::concurrency::WorkerPool;

/// Create one issuing worker per used controller in this process, using the preferred device's
/// placement on first access.
Worker& drive_worker(unsigned drive, unsigned preferred) {
  static std::array<std::once_flag, drive_count> startup;
  static std::array<std::unique_ptr<Worker>, drive_count> workers;
  std::call_once(startup.at(drive), [&] {
    const auto execution = gpu::resolve_device_execution(static_cast<int>(preferred),
                                                         common::system::NumaTopology::Capture());
    workers[drive] = std::make_unique<Worker>(1, execution.placement.cpus,
                                              std::format("disk{}-gpu{}", drive, preferred),
                                              maximum_depth, &execution.placement, true);
  });
  return *workers[drive];
}

/// Keep per-controller device visibility, verification and timing resources together.
struct Verification final {
  /// Expose the pinned result words to CUDA through their mapped address.
  CUdeviceptr mapped_results{};
  /// Retain host-readable result words until the verification stream settles.
  std::unique_ptr<gpu::PinnedHostBuffer> status;
  /// Order visibility and optional integrity work for this controller.
  std::unique_ptr<gpu::ImageStream> stream;
  /// Retain the device context needed by verification operations.
  std::optional<gpu::DeviceContext> context;
  /// Fence progress on the verification stream.
  std::uintptr_t event{};

  /// Pair CUDA events around one group of integrity checks.
  struct Timing {
    /// Record the start of a verification batch on its stream.
    CUevent begin{};
    /// Record the end of the matching verification batch.
    CUevent end{};
  };

  /// Allocate event pairs only when per-batch timing is requested.
  std::unique_ptr<std::array<Timing, Wave::capacity / Wave::batch>> timing;

  /// Retire verification events and owned resources after their last use.
  ~Verification() {
    if (timing)
      for (auto& pair : *timing) {
        if (pair.begin)
          context->DestroyEvent(reinterpret_cast<std::uintptr_t>(pair.begin));
        if (pair.end)
          context->DestroyEvent(reinterpret_cast<std::uintptr_t>(pair.end));
      }
    if (event)
      context->DestroyEvent(event);
  }
};

/// Retain file and queue registrations independently of uncertain CUDA work.
struct Route final {
  /// Preserve the route itself when external operations cannot be proven retired.
  std::shared_ptr<Route> quarantine;
  /// Pin the selected tensor generation across all registered reads.
  std::shared_ptr<const tensor::Object> object;
  /// Hold the descriptors used to admit and recheck each member.
  std::vector<FileHandle> files;
  /// Assign a separate asynchronous file queue to each participating controller.
  std::array<std::shared_ptr<detail::DiskRing>, drive_count> rings;
  /// Serialize changes to exceptional resource retention during failure.
  std::mutex failure_mutex;
  /// Retain only verification streams whose physical completion remains uncertain.
  std::array<std::unique_ptr<Verification>, drive_count> uncertain;
};

/// Find the next sparse region from an explicit byte offset or report a filesystem error.
std::uint64_t next_hole(int fd, std::uint64_t offset) {
  const auto hole = ::lseek(fd, static_cast<off_t>(offset), SEEK_HOLE);
  if (hole < 0)
    throw errno_error("locate materialized tensor file data");
  return static_cast<std::uint64_t>(hole);
}

/// Bind dedicated partition storage to the selected device arena after validating the PCI identity.
void register_raw(int fd, int arena, const std::string& pci) {
  unsigned domain{}, bus{}, device{}, function{};
  if (std::sscanf(pci.c_str(), "%x:%x:%x.%x", &domain, &bus, &device, &function) != 4 ||
      device > 31 || function > 7)
    throw std::runtime_error("invalid CUDA PCI identity");
  nvme_vram_mapping request{arena, domain, bus, device * 8 + function, gpu::kDmaSourceBytes};
  if (::ioctl(fd, NVME_VRAM_MAP, &request))
    throw errno_error("map dedicated NVMe tensor ranges");
}
}  // namespace

/// Own the admitted reader route, controller dispatch and optional verification until retirement.
struct FileDmaReader::State final {
  /// Keep the immutable tensor member and index records alive.
  std::shared_ptr<const tensor::Object> object;
  /// Borrow the device pool for grants, visibility and shared controller capacity.
  gpu::DeviceDmaPool& pool;
  /// Retain queue limits, selected members and observations fixed at admission.
  DiskQueue options;
  /// Count storage registrations and verification resources retained across reads.
  DiskResources resources{};
  /// Map partitions and namespaces on the same physical device to one controller.
  std::array<unsigned, kMaxTensorShards> controllers{};
  /// Store the checked device capability and its revocation state.
  gpu::DmaCapability live;
  /// Share the registered storage objects across issuing workers.
  std::shared_ptr<Route> route = std::make_shared<Route>();
  /// Own verification state for each admitted controller.
  std::array<std::unique_ptr<Verification>, drive_count> checks;
  /// Borrow the process-local issuing worker selected for each drive.
  std::array<Worker*, drive_count> workers{};
  /// Locate the fixed registration associated with each shard.
  std::array<unsigned, kMaxTensorShards> registration{};
  /// Cache the earliest hole for checking sparse-file ranges before submission.
  std::array<std::uint64_t, kMaxTensorShards> first_hole{};
  /// Retain the operation that establishes device visibility for completed reads.
  std::optional<gpu::DmaVisibility> visibility;
  /// Distinguish partition transfers from registered filesystem reads.
  bool raw{};
  /// Allow application reads only after admission has succeeded.
  std::atomic<bool> admitted{};
  /// Permanently block further transfers after an unsafe route failure.
  std::atomic<bool> revoked{};

  /// Validate the queue and register every selected member against the current device, preparing
  /// visibility and verification resources per controller.
  explicit State(std::shared_ptr<const tensor::Object> owner, gpu::DeviceDmaPool& source,
                 std::string consumers, DiskQueue config)
      : object(std::move(owner)), pool(source), options(config), live(source.Recheck()) {
    if (!object || consumers.empty() || consumers.size() > 256 || !options.depth ||
        options.depth > maximum_depth || !std::has_single_bit(options.chunk) ||
        options.chunk < 65536 || options.chunk > NVME_VRAM_MAX)
      throw std::invalid_argument("invalid disk DMA configuration");
    if (!pool.available() || pool.backing().resident_bytes > 1ULL << 30)
      throw std::runtime_error("unavailable DMA backing");
    route->object = object;
    const auto& manifest = object->manifest();
    auto& id = live.identity;
    raw = manifest.control.backend == CompileBackend::RawRegion;
    id.route = raw ? gpu::DmaRoute::RawRegion : gpu::DmaRoute::File;
    id.producer = gpu::live_dma_producer(id.route);
    id.object = tensor::uuid_text(manifest.control.object) + "/" +
                common::io::sha256_hex(manifest.control.checksum);
    id.generation = manifest.control.generation;
    id.consumers = std::move(consumers);
    id.negotiated_format = std::format("tensor-v{}-{}-{}-{}-{:016x}", manifest.control.version,
                                       tensor::split_name(object->split()), options.depth,
                                       options.chunk, options.shards);
    live.state = gpu::DmaState::CheckPending;
    live.reason = "disk DMA requires physical transfer and consumer evidence";
    const auto arena = pool.registration_fd();
    common::io::Sha256Hasher mounts, filesystems;
    route->files.resize(manifest.members.size());
    for (unsigned i = 0; i < manifest.members.size(); ++i) {
      if (!(options.shards & (1ULL << i)))
        continue;
      auto& file = route->files[i];
      file = object->shard(i).file.open_direct();
      const auto& member = manifest.members[i];
      if (gpu::kDmaSlotBytes % member.alignment || options.chunk % member.alignment)
        throw std::runtime_error("unsupported direct tensor grant alignment");
      struct statx status{};
      if (::statx(file.get(), "", AT_EMPTY_PATH, STATX_BASIC_STATS | STATX_MNT_ID, &status) ||
          !(status.stx_mask & STATX_MNT_ID))
        throw errno_error("identify tensor mount");
      filesystems.Update(member.filesystem);
      const auto register_mount = [&](const std::string& pci, const std::string& path) {
        const auto topology = std::format("{}:{}:{};", path, status.stx_mnt_id, status.stx_ino);
        // All namespaces and partitions on a device charge its PCI function.
        controllers[i] = pool.disk_owner().RegisterDrive(common::io::sha256_bytes(
            {reinterpret_cast<const std::uint8_t*>(pci.data()), pci.size()}));
        mounts.Update({reinterpret_cast<const std::uint8_t*>(topology.data()), topology.size()});
      };
      if (raw) {
        (void)std::filesystem::canonical(
            std::format("/sys/dev/char/{}:{}", status.stx_rdev_major, status.stx_rdev_minor));
        const auto controller = object->shard(i).file.raw_controller();
        register_mount(controller.pci, std::format("{}:ns{}", controller.pci, controller.nsid));
        register_raw(file.get(), arena, id.pci);
        ++resources.registrations;
      } else {
        const auto block =
            common::system::nvme_block(makedev(status.stx_dev_major, status.stx_dev_minor));
        // Dense files report EOF. Only sparse files need further queries, and
        // these descriptors are used exclusively for explicitly offset reads.
        first_hole[i] = next_hole(file.get(), 0);
        register_mount(block.pci, block.node.native());
      }
    }
    for (unsigned drive = 0; drive < drive_count; ++drive) {
      std::vector<FileHandle> files;
      for (unsigned i = 0; i < route->files.size(); ++i)
        if ((options.shards & (1ULL << i)) && controllers[i] == drive) {
          registration[i] = static_cast<unsigned>(files.size());
          files.emplace_back(std::move(route->files[i]));
        }
      if (files.empty())
        continue;
      workers[drive] = &drive_worker(drive, pool.disk_owner().PreferredDevice(drive));
      if (!raw) {
        route->rings[drive] = detail::register_disk_files(files, pool, options.depth);
        resources.registrations += static_cast<unsigned>(files.size());
      }
      for (unsigned i = 0; i < route->files.size(); ++i)
        if ((options.shards & (1ULL << i)) && controllers[i] == drive)
          route->files[i] = std::move(files[registration[i]]);
    }
    id.filesystem = common::io::sha256_hex(filesystems.Finish());
    id.mount = common::io::sha256_hex(mounts.Finish());
    bound([&] {
      visibility.emplace(pool.context().device());
      for (unsigned drive = 0; drive < drive_count; ++drive)
        if (workers[drive]) {
          auto& verification = checks[drive];
          verification = std::make_unique<Verification>();
          verification->context.emplace(pool.context());
          verification->event = verification->context->CreateEvent();
          ++resources.events;
          if (options.observation.timing) {
            verification->timing =
                std::make_unique<std::array<Verification::Timing, Wave::capacity / Wave::batch>>();
            for (auto& pair : *verification->timing) {
              ensure_cuda_driver_ok(cuEventCreate(&pair.begin, CU_EVENT_DEFAULT),
                                    "allocate SHA start");
              ensure_cuda_driver_ok(cuEventCreate(&pair.end, CU_EVENT_DEFAULT),
                                    "allocate SHA completion");
              resources.events += 2;
            }
          }
          verification->stream = std::make_unique<gpu::ImageStream>(pool.context());
          ++resources.streams;
          verification->status = gpu::PinnedHostBuffer::ForCurrentDevice(
              false, {}, {}, +[](void* address, std::size_t bytes, unsigned flags) {
                return cuMemHostRegister(address, bytes, flags | CU_MEMHOSTREGISTER_DEVICEMAP);
              });
          verification->status->ensure_bytes(Wave::capacity * sizeof(std::uint32_t));
          ++resources.status_allocations;
          resources.status_bytes += verification->status->capacity_bytes();
          ensure_cuda_driver_ok(cuMemHostGetDevicePointer(&verification->mapped_results,
                                                          verification->status->data(), 0),
                                "map compact GPU integrity results");
        }
    });
  }

  /// Quarantine the pool and retain the affected verification and storage owners when completion is
  /// uncertain.
  void retain_uncertain(unsigned drive) noexcept {
    pool.Quarantine();
    std::lock_guard lock(route->failure_mutex);
    if (checks[drive])
      route->uncertain[drive] = std::move(checks[drive]);
    route->quarantine = route;
  }

  /// Run work under the pool context, preserving the primary failure through restoration and
  /// retaining resources on terminal failure.
  template <class Work>
  void bound(Work&& work, unsigned drive = drive_count, FirstCause* cause = nullptr) {
    // Keep custody here until Run has reported both the operation and the
    // context restoration. No revocation is published by the scope itself.
    gpu::CudaContextScope scope({nullptr, nullptr});
    std::exception_ptr primary;
    try {
      scope.Run([&] {
        try {
          pool.context().Bind();
          work();
        } catch (...) {
          primary = std::current_exception();
          if (cause)
            cause->record(primary);
        }
      });
    } catch (...) {
      if (cause)
        cause->record();
      if (scope.terminal()) {
        if (drive < drive_count)
          retain_uncertain(drive);
        else
          for (unsigned i = 0; i < drive_count; ++i)
            retain_uncertain(i);
      }
      if (!primary)
        throw;
    }
    if (primary)
      std::rethrow_exception(primary);
  }

  /// Synchronize pending work for one controller or preserve it under quarantine when settlement
  /// fails.
  void settle_pending(unsigned drive, bool& pending, FirstCause* cause = nullptr) noexcept {
    auto& verification = checks[drive];
    if (!pending || !verification)
      return;
    try {
      bound(
          [&] {
            verification->stream->Synchronize();
            pending = false;
          },
          drive, cause);
    } catch (...) {
      retain_uncertain(drive);
    }
  }

  /// Withdraw read admission and mark the capability revoked once.
  void revoke() noexcept {
    admitted = false;
    if (!revoked.exchange(true))
      live.state = gpu::DmaState::Revoked;
  }

  /// Revalidate every member selected by the immutable shard mask.
  void recheck() const {
    for (unsigned i = 0; i < route->files.size(); ++i)
      if (options.shards & (1ULL << i))
        check(i);
  }

  /// Check the registration and admitted file identity for a specific shard.
  void check(unsigned shard) const {
    (void)pool.registration_fd();
    const auto& file = object->shard(shard).file;
    file.require_unchanged();
    if (!raw)
      file.identity().file.RequireUnchanged(route->files[shard].get(), file.path());
  }

  /// Charge shared drive capacity, issue the bounded operations and account for their physical
  /// completion.
  void transfer(std::span<const Operation> ops, TensorRead& stats, std::stop_token stop,
                FirstCause& cause) {
    if (stop.stop_requested())
      throw ReadCancelled();
    (void)pool.registration_fd();
    std::uint64_t bytes{};
    for (const auto& op : ops)
      bytes = raw ? std::max<std::uint64_t>(bytes, op.size) : bytes + op.size;
    stats.peak_bytes = std::max(stats.peak_bytes, bytes);
    stats.peak_depth = std::max(stats.peak_depth, raw ? 1U : static_cast<unsigned>(ops.size()));
    auto& ring = route->rings[controllers[ops.front().shard]];

    /// Hold the controller load reservation until the associated reads have settled.
    struct Charge final {
      /// Borrow the common authority that apportions disk load.
      gpu::DeviceDmaPool& pool;
      /// Inspect the issuing ring before returning its shared capacity.
      const std::shared_ptr<detail::DiskRing>& ring;
      /// Accumulate the requested bytes and depth per controller.
      gpu::DeviceDmaPool::DiskLoads charges{};
      /// Record whether this group actually owns a capacity reservation.
      bool acquired{};

      /// Return granted capacity after retirement or quarantine the pool if settlement is
      /// uncertain.
      ~Charge() {
        if (!acquired)
          return;
        if (ring && !ring->settled())
          pool.Quarantine();
        else
          pool.ReturnCharge(charges);
      }
    } ticket{pool.disk_owner(), ring};

    if (options.observation.timing) {
      const auto queued = Clock::now();
      for (const auto& op : ops)
        op.stamp(options.observation, Edge::Queued, queued);
    }
    for (const auto& op : ops) {
      auto& load = ticket.charges.at(controllers.at(op.shard));
      ++load.depth;
      load.bytes += op.size;
    }
    for (;;) {
      const auto observed = ticket.pool.progress();
      if (ticket.pool.TryCharge(ticket.charges)) {
        ticket.acquired = true;
        break;
      }
      if (!ticket.pool.WaitProgress(observed, stop)) {
        unsubmitted(ops, options.observation);
        if (stop.stop_requested())
          throw ReadCancelled();
        throw std::runtime_error("disk DMA controller budget unavailable");
      }
    }
    try {
      if (ring)
        ring->run(route->files, ops, stats, stop, options.observation, pool.revocation_fd(), cause);
      else
        for (std::size_t index = 0; index < ops.size(); ++index) {
          const auto& op = ops[index];
          if (stop.stop_requested()) {
            unsubmitted(ops.subspan(index), options.observation);
            throw ReadCancelled();
          }
          nvme_vram_read request{op.offset, op.destination, op.size, 0};
          // The dedicated driver returns only after the controller retires its
          // command. Cancellation prevents subsequent submissions.
          const auto& observer = options.observation;
          if (observer.report)
            observer.report(observer.context, DiskTransferObservation::Phase::Submitted, 1, 0);
          if (observer.timing)
            op.stamp(observer, Edge::Submitted, Clock::now());
          const auto result = ::ioctl(route->files[op.shard].get(), NVME_VRAM_READ, &request);
          const auto error = errno;
          if (observer.timing)
            op.stamp(observer, Edge::Original, Clock::now(),
                     result ? -error : static_cast<int>(op.size));
          if (result)
            cause.record(std::make_exception_ptr(
                std::system_error(error, std::generic_category(), "dedicated NVMe tensor DMA")));
          if (observer.report)
            observer.report(observer.context, DiskTransferObservation::Phase::Settled, 1, 0);
          if (result) {
            unsubmitted(ops.subspan(index + 1), observer);
            throw std::system_error(error, std::generic_category(), "dedicated NVMe tensor DMA");
          }
        }
    } catch (...) {
      cause.record();
      throw;
    }
    stats.physical += static_cast<unsigned>(ops.size());
  }

  /// Build a bounded device request for a selected shard extent, fragment geometry and cache
  /// policy.
  gpu::DmaRequest request(const tensor::Selection& selection, tensor::Payload payload,
                          const tensor::Extent& source, SliceExtent::Part part, bool cache) const {
    const auto [relative, useful, size] = part;
    if (!(options.shards & (1ULL << source.shard)))
      throw std::invalid_argument("tensor extent is outside the admitted shard set");
    const auto& member = object->manifest().members.at(source.shard);
    gpu::SourceImageLayout layout{gpu::SourceLayout::Numeric,
                                  gpu::SourceChannels::Scalar,
                                  gpu::SourceElement::U8,
                                  useful,
                                  1,
                                  useful};
    if (payload == tensor::Payload::Image && source.padded <= gpu::kDmaSlotBytes) {
      const auto& sample = selection.sample;
      layout = {gpu::SourceLayout::Planar,
                gpu::SourceChannels::Rgb,
                gpu::SourceElement::F32,
                sample.width,
                sample.height,
                static_cast<std::uint32_t>(sample.row_stride),
                static_cast<std::uint32_t>(sample.plane_stride)};
    }
    if (payload == tensor::Payload::Image && source.padded > gpu::kDmaSlotBytes)
      layout = {gpu::SourceLayout::Numeric,
                gpu::SourceChannels::Scalar,
                gpu::SourceElement::F32,
                useful / 4,
                1,
                useful};
    const auto sample = payload == tensor::Payload::Semantics ? 0 : selection.sample.sample_id;
    return {{member.shard, object->manifest().control.generation, sample, source.offset + relative,
             static_cast<std::uint32_t>(selection.location.split), useful,
             object->manifest().control.checksum, source.digest},
            {layout, 0, useful},
            size,
            member.alignment,
            raw ? gpu::DmaProducer::RawRegion : gpu::DmaProducer::File,
            cache};
  }

  /// Read an admitted prefix, preserving the route on pressure and rechecking it after cancellation
  /// before propagating errors.
  TensorRead execute(std::span<const TensorDraw> draws, std::span<TensorFragment> output,
                     std::stop_token stop, bool cache, bool together = false, bool verify = true) {
    try {
      return transfer_prefix(draws, output, stop, cache, together, verify);
    } catch (const SourceCapacity&) {
      throw;
    } catch (const ReadCancelled&) {
      try {
        recheck();
      } catch (...) {
        revoke();
        throw;
      }
      throw;
    } catch (...) {
      revoke();
      throw;
    }
  }

  /// Retain complete hits and repeats, submit new extents and publish only physically settled and
  /// device-visible grants.
  TensorRead transfer_prefix(std::span<const TensorDraw> draws, std::span<TensorFragment> output,
                             std::stop_token stop, bool cache, bool together, bool verify) {
    if (revoked || !pool.available())
      throw std::runtime_error("disk DMA route revoked");
    std::array<TensorFragment, Wave::ranges> staging{};
    std::array<unsigned, Wave::ranges> shards{}, aliases{};
    std::array<bool, Wave::ranges> writers{}, submitted{};
    std::array<bool, kMaxTensorShards> touched{};
    Wave wave{};
    TensorRead stats;
    const auto limit = std::min(output.size(), staging.size());
    // Simultaneous draws occupy disjoint portions of one bounded request
    // array. Prefix admission reuses its first portion one extent at a time.
    std::array<gpu::DmaRequest, gpu::kDmaSlots> requests{};
    std::array<gpu::DeviceDmaPool::Lease, gpu::kDmaSlots> leases{};
    std::array<tensor::Extent, gpu::kDmaSlots> extents{};
    std::array<unsigned, gpu::kDmaSlots> lengths{};
    const auto check_shard = [&](unsigned shard) {
      if (verify && !touched[shard])
        check(shard);
      touched[shard] = true;
    };
    const auto prepare = [&](unsigned draw, unsigned first) {
      const auto selected = object->select(draws[draw].sample);
      const auto payload = draws[draw].payload;
      const auto& source = selected.extent(payload);
      const auto extent_bytes = SliceExtent::checked(source.useful, source.padded);
      const unsigned group = together ? draw : 0;
      const unsigned base = together ? first : 0;
      if (together) {
        if (!source.useful)
          throw std::invalid_argument("invalid simultaneous extent");
        if (!extent_bytes || group == lengths.size() ||
            extent_bytes->count() > requests.size() - base || extent_bytes->count() > limit - first)
          throw SourceCapacity{};
      } else {
        if (!extent_bytes)
          throw std::runtime_error("tensor extent exceeds the physical source cap");
        if (extent_bytes->count() > limit - first) {
          if (!first)
            throw std::invalid_argument("fragment output cannot hold the first tensor extent");
          return false;
        }
        check_shard(source.shard);
      }
      extents[group] = source;
      lengths[group] = extent_bytes->count();
      for (unsigned i = 0; i < lengths[group]; ++i) {
        auto& fragment = staging[first + i];
        const auto part = extent_bytes->part(i);
        fragment.draw = draw;
        fragment.sample = selected.sample;
        fragment.payload = payload;
        fragment.relative = part.relative;
        fragment.extent_bytes = extent_bytes->useful;
        requests[base + i] = request(selected, payload, source, part, cache);
        shards[first + i] = source.shard;
      }
      return true;
    };
    /// Distinguish temporary slot pressure from a group that cannot fit the pool.
    using Admission = gpu::DeviceDmaPool::Admission;
    Admission grouped{};
    if (together) {
      unsigned count = 0;
      for (unsigned i = 0; i < draws.size(); ++i) {
        prepare(i, count);
        count += lengths[i];
      }
      grouped = pool.AcquireGroup(std::span(requests).first(count), std::span(leases).first(count),
                                  std::span(lengths).first(draws.size()),
                                  std::span(writers).first(count));
      if (grouped == Admission::Impossible)
        throw SourceCapacity{};
      if (grouped == Admission::Pressure)
        return stats;
    }
    for (unsigned i = 0; i < std::min<std::size_t>(draws.size(), Wave::capacity); ++i) {
      if (stop.stop_requested())
        throw ReadCancelled();
      const auto first = stats.fragments;
      if (!together && !prepare(i, first))
        break;
      const unsigned group = together ? i : 0;
      const unsigned base = together ? first : 0;
      const auto& source = extents[group];
      const auto count = lengths[group];
      if (together)
        check_shard(source.shard);
      const auto specs = std::span(requests).subspan(base, count);
      // A hit or repeat is a complete extent, never a mix of retained and
      // newly written fragments. Keep the first draw pinned through publication.
      for (unsigned j = 0; !together && j + count <= first; ++j) {
        unsigned part = 0;
        while (part < count && staging[j + part].lease &&
               staging[j + part].lease.grant().request == specs[part])
          ++part;
        if (part != count)
          continue;
        for (part = 0; part < count; ++part)
          aliases[first + part] = j + part + 1;
        ++stats.repeats;
        break;
      }
      if (!aliases[first]) {
        const auto admitted_group =
            together ? grouped : pool.AcquireGroup(specs, std::span(leases).first(count));
        if (admitted_group == Admission::Impossible) {
          if (first)
            break;
          throw SourceCapacity{};
        }
        if (admitted_group == Admission::Pressure)
          break;
        if (together ? !writers[first] : admitted_group == Admission::Cached)
          stats.cache_hits += count;
        for (unsigned part = 0; part < count; ++part) {
          staging[first + part].lease = std::move(leases[base + part]);
          if (!together)
            writers[first + part] = admitted_group == Admission::Write;
        }
      }
      stats.fragments += count;
      if (writers[first]) {
        auto& job = wave.jobs[wave.count++];
        job.first = first;
        job.count = count;
        if (verify)
          std::ranges::copy(source.digest, job.digest);
        stats.padded += source.padded;
        stats.useful += source.useful;
      }
      if (options.observation.assignment) {
        const auto controller = controllers.at(source.shard);
        options.observation.assignment(
            options.observation.context, controller, pool.disk_owner().PreferredDevice(controller),
            options.rank, source.shard, pool.context().device(), draws[i].sample,
            writers[first] ? static_cast<std::uint32_t>(source.padded) : 0);
      }
      ++stats.draws;
    }
    if (stats.draws == 0 && !pool.available())
      throw std::runtime_error("source pool lost during reservation");
    FirstCause cause;
    const auto process = [&](unsigned drive, TensorRead& local) {
      auto& verification = checks[drive];
      if (!verification || revoked || !pool.available())
        throw std::runtime_error("disk controller revoked");
      Wave work{};
      for (unsigned j = 0; j < wave.count; ++j)
        if (controllers[shards[wave.jobs[j].first]] == drive)
          work.jobs[work.count++] = wave.jobs[j];
      bool integrity_pending = false, recorded = false;
      unsigned launched = 0;
      auto* verified = static_cast<std::uint32_t*>(verification->status->data());
      if (verify)
        std::fill_n(verified, work.count, 0U);
      const auto await_verification = [&] {
        if (!integrity_pending)
          return;
        bound(
            [&] {
              recorded = false;
              ensure_cuda_driver_ok(
                  cuEventSynchronize(reinterpret_cast<CUevent>(verification->event)),
                  "retire GPU tensor verification");
              integrity_pending = false;
              if (!std::all_of(verified, verified + launched,
                               [](auto value) { return value == 1; })) {
                if (options.observation.invalid)
                  for (unsigned j = 0; j < launched; ++j)
                    if (verified[j] != 1)
                      for (unsigned f = 0; f < work.jobs[j].count; ++f) {
                        const auto index = work.jobs[j].first + f;
                        options.observation.invalid(options.observation.context, shards[index],
                                                    staging[index].lease.grant(),
                                                    work.fragments[index].words, verified[j]);
                      }
                throw std::runtime_error("tensor payload SHA-256 differs");
              }
              local.verified = launched;
              if (verification->timing) {
                const auto checked = Clock::now();
                for (unsigned j = 0; j < launched; ++j) {
                  float ms{};
                  if (j % Wave::batch == 0) {
                    auto& pair = verification->timing->at(j / Wave::batch);
                    ensure_cuda_driver_ok(cuEventElapsedTime(&ms, pair.begin, pair.end),
                                          "measure GPU SHA verification");
                  }
                  options.observation.timing(options.observation.context,
                                             {.edge = Edge::Verified,
                                              .at = checked,
                                              .draw = staging[work.jobs[j].first].draw,
                                              .sha_gpu_ns = static_cast<std::uint64_t>(ms * 1e6)});
                }
              }
            },
            drive, &cause);
      };
      try {
        std::array<Operation, maximum_depth> ops{};
        unsigned queued = 0, ready = 0;
        for (unsigned i = 0; i < stats.fragments; ++i)
          if (writers[i] && controllers[shards[i]] == drive) {
            // A sparse read requires filesystem zero-fill, which cannot target
            // peer memory. Reject the entire grant before handing it to io_uring.
            const auto& request = staging[i].lease.grant().request;
            const auto end = request.key.extent + request.padded_bytes;
            if (!raw && first_hole[shards[i]] < end &&
                next_hole(route->files[shards[i]].get(), request.key.extent) < end)
              throw std::runtime_error("tensor DMA grant contains a file hole");
            const auto access = staging[i].lease.Submit();
            submitted[i] = true;
            const auto& grant = access.grant;
            const auto& spec = grant.request;
            const auto& member = object->manifest().members[shards[i]];
            const auto base = grant.arena_offset();
            // The pool owns disjoint grants and the retained object owns extents.
            // Qualification/validation audits those boundaries; production uses them.
            if (verify) {
              if (grant.ticket.slot >= gpu::kDmaSlots ||
                  grant.offset > gpu::kDmaSlotBytes - spec.padded_bytes || base % spec.alignment ||
                  spec.key.extent % spec.alignment || spec.key.object != member.shard ||
                  access.dma_buf != pool.registration_fd())
                throw std::runtime_error("tensor destination mapping changed");
              (void)tensor::extent_end(spec.key.extent, spec.padded_bytes, member.bytes);
              for (unsigned j = 0; j < i; ++j)
                if (writers[j]) {
                  const auto& other = staging[j].lease.grant();
                  if (other.arena_offset() < base + spec.padded_bytes &&
                      base < other.arena_offset() + other.request.padded_bytes)
                    throw std::runtime_error("overlapping tensor destination grants");
                }
              work.fragments[i] = {reinterpret_cast<const std::uint32_t*>(access.address),
                                   spec.padded_bytes};
            }
            for (unsigned offset = 0; offset < spec.padded_bytes;) {
              const auto bytes = std::min(options.chunk, spec.padded_bytes - offset);
              if (verify && (!grant.contains(offset, bytes) || bytes % member.alignment))
                throw std::runtime_error("DMA request exceeds tensor grant");
              ops[queued++] = {shards[i],
                               spec.key.extent + offset,
                               base + offset,
                               bytes,
                               registration[shards[i]],
                               staging[i].draw,
                               staging[i].relative + offset};
              offset += bytes;
              if (queued == options.depth) {
                transfer({ops.data(), queued}, local, stop, cause);
                queued = 0;
              }
            }
            const auto& job = work.jobs[ready];
            if (i + 1 != job.first + job.count)
              continue;
            // Production drains the physical requests and makes the whole group
            // visible once. Explicit validation overlaps SHA with later transfers.
            ++ready;
            if (ready < work.count && (!verify || ready - launched < Wave::batch))
              continue;
            if (queued) {
              transfer({ops.data(), queued}, local, stop, cause);
              queued = 0;
            }
            bound(
                [&] {
                  visibility->AfterCompletion();
                  Verification::Timing* timing{};
                  if (options.observation.timing) {
                    const auto visible = Clock::now();
                    for (unsigned j = launched; j < ready; ++j)
                      options.observation.timing(
                          options.observation.context,
                          {Edge::Visible, visible, staging[work.jobs[j].first].draw});
                    if (verify)
                      timing = &verification->timing->at(launched / Wave::batch);
                  }
                  if (!verify) {
                    launched = ready;
                    return;
                  }
                  Wave batch = work;
                  batch.count = ready - launched;
                  std::copy_n(work.jobs + launched, batch.count, batch.jobs);
                  recorded = false;
                  integrity_pending = true;
                  if (timing)
                    verification->stream->Record(reinterpret_cast<std::uintptr_t>(timing->begin));
                  gpu::ensure_cuda_ok(
                      detail::verify_integrity(
                          batch,
                          reinterpret_cast<std::uint32_t*>(verification->mapped_results) + launched,
                          reinterpret_cast<cudaStream_t>(verification->stream->native_handle())),
                      "verify GPU tensor SHA-256");
                  if (timing)
                    verification->stream->Record(reinterpret_cast<std::uintptr_t>(timing->end));
                  verification->stream->Record(verification->event);
                  recorded = true;
                  launched = ready;
                  ++local.verification_batches;
                },
                drive, &cause);
          }
        await_verification();
        if (launched != work.count)
          throw std::runtime_error("incomplete tensor transfer wave");
        local.completed = work.count;
      } catch (...) {
        auto primary = std::current_exception();
        cause.record(primary);
        bool cancelled = false;
        try {
          throw;
        } catch (const ReadCancelled&) {
          cancelled = true;
        } catch (...) {
        }
        if (integrity_pending && recorded && verification) {
          try {
            await_verification();
          } catch (...) {
            if (cancelled)
              primary = std::current_exception();
          }
        }
        settle_pending(drive, integrity_pending, &cause);
        const auto& ring = route->rings[drive];
        const bool lost = ring && !ring->settled();
        if (lost || integrity_pending) {
          // Uncertain external completion requires process-lifetime custody of
          // the ring and registered file objects, independent of CUDA retirement.
          retain_uncertain(drive);
        }
        std::rethrow_exception(primary);
      }
    };

    /// Coordinate disjoint controller tasks and join submitted work even after a partial dispatch
    /// failure.
    struct Dispatch {
      /// Borrow the transfer body while all controller jobs remain joined to this scope.
      const decltype(process)& issue;
      /// Supply timing and assignment hooks to each issuing worker.
      const DiskTransferObservation& observation;
      /// Store the separate transfer result produced by each controller.
      std::array<TensorRead, drive_count> results{};
      /// Remember when work entered the queue for measuring dispatch delay.
      std::array<std::chrono::steady_clock::time_point, drive_count> queued{};
      /// Track physical return of each dispatched worker before releasing borrowed state.
      std::latch done{drive_count};
      /// Collect the first substantive failure across issuing controllers.
      FirstCause& cause;

      /// Run a controller's assigned work, capturing timing and failure evidence and signaling
      /// completion.
      static void run(void* opaque, std::size_t index) noexcept {
        auto& work = *static_cast<Dispatch*>(opaque);
        if (work.queued[index] != std::chrono::steady_clock::time_point{})
          work.results[index].controller_wait =
              std::chrono::duration_cast<std::chrono::nanoseconds>(
                  std::chrono::steady_clock::now() - work.queued[index]);
        const auto start = work.observation.cpu_clock ? work.observation.cpu_clock() : 0;
        try {
          work.issue(static_cast<unsigned>(index), work.results[index]);
        } catch (...) {
          work.cause.record();
        }
        if (work.observation.cpu_clock)
          work.results[index].controller_cpu_ns = work.observation.cpu_clock() - start;
        work.done.count_down();
      }
    } dispatch{.issue = process, .observation = options.observation, .cause = cause};

    std::array<std::optional<Worker::BorrowedTask>, drive_count> tasks{};
    std::array<bool, drive_count> active{};
    for (unsigned j = 0; j < wave.count; ++j)
      active[controllers[shards[wave.jobs[j].first]]] = true;
    try {
      for (unsigned drive = 0; drive < drive_count; ++drive) {
        if (active[drive]) {
          try {
            if (options.observation.issued || options.observation.timing)
              dispatch.queued[drive] = std::chrono::steady_clock::now();
            workers[drive]->enqueue_borrowed(tasks[drive].emplace(&dispatch, drive, Dispatch::run));
            continue;
          } catch (...) {
            cause.record();
          }
        }
        dispatch.done.count_down();
      }
      dispatch.done.wait();
      for (const auto& result : dispatch.results) {
        stats.controller_wait += result.controller_wait;
        stats.controller_cpu_ns += result.controller_cpu_ns;
        stats.peak_bytes += result.peak_bytes;
        stats.peak_depth += result.peak_depth;
        stats.physical += result.physical;
        stats.completed += result.completed;
        stats.verified += result.verified;
        stats.verification_batches += result.verification_batches;
        stats.cancellations += result.cancellations;
      }
      if (cause.failure)
        std::rethrow_exception(cause.failure);
      if (revoked || !pool.available())
        throw std::runtime_error("disk DMA lost before publication");
      if (verify)
        for (unsigned i = 0; i < touched.size(); ++i)
          if (touched[i])
            check(i);
      if (stop.stop_requested())
        throw ReadCancelled();
      for (unsigned i = 0; i < stats.fragments; ++i) {
        auto& lease = staging[i].lease;
        if (writers[i]) {
          submitted[i] = false;
          lease = lease.PublishAndRead({.original = true, .visible = true, .valid_payload = true});
        } else if (aliases[i]) {
          lease = pool.Acquire(staging[aliases[i] - 1].lease.grant().ticket);
          if (!lease)
            throw std::runtime_error("tensor alias lost its published grant");
        }
      }
      for (unsigned i = 0; i < stats.fragments; ++i) {
        if (admitted)
          staging[i].lease.RetainRegistration(route);
        if (writers[i] && options.observation.completed)
          options.observation.completed(options.observation.context, staging[i].lease.grant());
        output[i] = std::move(staging[i]);
      }
      if (options.observation.timing) {
        const auto published = Clock::now();
        for (unsigned i = 0; i < wave.count; ++i)
          options.observation.timing(options.observation.context,
                                     {Edge::Published, published, output[wave.jobs[i].first].draw});
      }
      return stats;
    } catch (...) {
      const auto primary = std::current_exception();
      for (unsigned i = 0; i < stats.fragments; ++i)
        if (submitted[i]) {
          auto& lease = staging[i].lease;
          if (!pool.available())
            lease.Quarantine();
          else
            try {
              lease.Complete({true, stats.cancellations != 0, true, false, false});
            } catch (...) {
              pool.Quarantine();
            }
        }
      std::rethrow_exception(primary);
    }
  }
};

FileDmaReader::FileDmaReader(std::shared_ptr<const tensor::Object> object, gpu::DeviceDmaPool& pool,
                             std::string consumers, DiskQueue options)
    : state_(std::make_unique<State>(std::move(object), pool, std::move(consumers), options)) {
}

FileDmaReader::~FileDmaReader() = default;

DiskResources FileDmaReader::resources() const noexcept {
  return state_->resources;
}

const gpu::DmaCapability& FileDmaReader::capability() const noexcept {
  return state_->live;
}

void FileDmaReader::require_admitted() const {
  if (!state_->admitted || state_->revoked || !state_->pool.available())
    throw std::runtime_error("disk DMA admission lost");
  // Held registrations pin the admitted immutable files. Revalidation belongs
  // to admission and explicit integrity checks, not every consumer turn.
  if (!state_->options.verify_payload)
    return;
  try {
    state_->recheck();
  } catch (...) {
    state_->revoke();
    throw;
  }
}

TensorRead FileDmaReader::probe(std::span<const TensorDraw> draws, std::stop_token stop) {
  std::array<TensorFragment, Wave::ranges> grants{};
  return state_->execute(draws, grants, stop, false);
}

void FileDmaReader::qualify(std::stop_token stop) {
  auto& state = *state_;
  const auto& identity = state.live.identity;
  // Each held raw registration was opened through BlockTarget::open_direct.
  // Its enrollment hash, partition identity and append-only generation were
  // checked before NVME_VRAM_PIN and NVME_VRAM_MAP. Recheck every enrolled
  // endpoint, independently of physical GPU verification below.
  if (state.raw) {
    const auto registered =
        std::ranges::count_if(state.route->files, [](const auto& file) { return file.get() >= 0; });
    if (!registered || state.resources.registrations != registered)
      throw std::runtime_error("incomplete raw endpoint authority");
    state.recheck();
  }
  if (state.admitted)
    throw std::logic_error("disk consumer already qualified");
  if (identity.consumers != application_consumer)
    throw std::invalid_argument("unknown application disk reader");
  const auto& object = *state.object;
  std::array<bool, kMaxTensorShards> seen{};
  unsigned required{}, consumed{};
  for (unsigned slot = 0; slot < object.membership().slots; ++slot) {
    const auto& location = object.manifest().locations.at(object.membership().first + slot);
    if (!(state.options.shards & (1ULL << location.shard)) || seen.at(location.shard) ||
        !object.entry(slot).eligible())
      continue;
    seen.at(location.shard) = true;
    for (const auto entry : tensor::payloads) {
      const auto payload = entry.value;
      ++required;
      const TensorDraw draw{slot, payload};
      std::array<TensorFragment, gpu::kDmaSlots> row{};
      TensorRead issued;
      do {
        const auto progress = state.pool.progress();
        issued = state.execute({&draw, 1}, row, stop, false);
        if (issued.draws)
          break;
        if (!state.pool.WaitProgress(progress, stop)) {
          if (!state.pool.available())
            throw std::runtime_error("disk qualification revoked");
          throw ReadCancelled();
        }
      } while (true);
      if (issued.draws != 1 || !issued.physical || issued.verified != 1 || issued.cancellations)
        throw std::runtime_error("disk DMA qualification did not retire a cold physical read");
      const auto selected = object.select(slot);
      const auto& source = selected.extent(payload);
      Wave wave{};
      wave.count = 1;
      auto& job = wave.jobs[0];
      job.count = issued.fragments;
      std::ranges::copy(source.digest, job.digest);
      const auto drive = state.controllers.at(source.shard);
      auto& verification = state.checks[drive];
      const auto native = reinterpret_cast<CUstream>(verification->stream->native_handle());
      auto* result = static_cast<std::uint32_t*>(verification->status->data());
      *result = 0;
      for (unsigned i = 0; i < issued.fragments; ++i)
        row[i].lease.RetainRegistration(state.route);
      detail::SubmittedReaders readers(state.pool, row, issued.fragments, stop);
      for (unsigned i = 0; i < issued.fragments; ++i)
        wave.fragments[i] = {reinterpret_cast<const std::uint32_t*>(readers[i].address),
                             readers[i].grant.request.padded_bytes};
      // This is a second independent submission through the published CUDA
      // reader, after the external writer and producer verifier have retired.
      bool pending = false;
      try {
        state.bound(
            [&] {
              pending = true;
              gpu::ensure_cuda_ok(
                  detail::verify_integrity(
                      wave, reinterpret_cast<std::uint32_t*>(verification->mapped_results),
                      reinterpret_cast<cudaStream_t>(native)),
                  "consume published disk DMA ranges");
              readers.complete(native, true);
              verification->stream->Synchronize();
              pending = false;
            },
            drive);
      } catch (...) {
        state.settle_pending(drive, pending);
        state.revoke();
        throw;
      }
      if (*result != 1 || !state.pool.available())
        throw std::runtime_error("disk DMA reader integrity or retirement failed");
      if (stop.stop_requested())
        throw ReadCancelled();
      ++consumed;
    }
  }
  if (!required || required != consumed)
    throw std::runtime_error("no complete physical disk consumer evidence");
  const gpu::DmaEvidence proof{.identity = identity,
                               .installed = state.live.state == gpu::DmaState::CheckPending,
                               .physical_transfer = consumed != 0,
                               .visible = consumed == required,
                               .final_release = state.pool.available(),
                               .exact_result = consumed == required,
                               .all_consumers = consumed == required,
                               .explicit_raw_authority = state.raw,
                               .unlock_boot_verified = identity.unlock};
  if (stop.stop_requested())
    throw ReadCancelled();
  try {
    state.recheck();
    if (state.pool.Recheck().state == gpu::DmaState::Revoked ||
        gpu::live_dma_producer(state.live.identity.route) != state.live.identity.producer)
      state.live.state = gpu::DmaState::Revoked;
    auto result = gpu::evaluate_dma(state.live, proof, true, false);
    state.live = std::move(result.capability);
    state.admitted = result.admitted;
  } catch (...) {
    state.revoke();
    throw;
  }
  if (!state.admitted)
    throw std::runtime_error(state.live.reason);
}

TensorRead FileDmaReader::read(std::span<const TensorDraw> draws, std::span<TensorFragment> output,
                               std::stop_token stop) {
  if (!state_->admitted)
    throw std::runtime_error("tensor read requires qualified disk DMA");
  return state_->execute(draws, output, stop, state_->options.cache, false,
                         state_->options.verify_payload);
}

TensorRead FileDmaReader::read_group(std::span<const TensorDraw> draws,
                                     std::span<TensorFragment> output, std::stop_token stop) {
  if (!state_->admitted)
    throw std::runtime_error("tensor read requires qualified disk DMA");
  return state_->execute(draws, output, stop, state_->options.cache, true,
                         state_->options.verify_payload);
}
}  // namespace mmltk::backend::data
