#include "device_dma_pool.h"
#include "common/io/file_memory.h"
#include "pch_std.h"
#include "pch_linux.h"
#include <linux/futex.h>
#include <sys/inotify.h>
#include "common/io/poll.h"
#include "frameworks/gpu/cuda/cuda_context_scope.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include "frameworks/gpu/image/device_context.h"
#include "detail/dma_receipt_watch.h"
#include "device_dma_buffer.h"
#include "dma_capability.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include "detail/nccl_publication.h"

namespace mmltk::frameworks::gpu {
namespace {
/// Owns control, watch and duplicated backing descriptors during pool setup and shutdown.
using common::io::ScopedFd;
/// Number of independently grantable range records per physical slot.
constexpr std::uint32_t kRanges = kDmaRangesPerSlot;
/// Marks exclusive write ownership of a range.
constexpr std::uint32_t kWriting = 1U << 31;
/// Indicates a published range whose reader count occupies the lower bits.
constexpr std::uint32_t kPublished = 1U << 30;
/// Masks the reader count and defines its saturation limit.
constexpr std::uint32_t kReaders = kPublished - 1;
/// Closes a published range to new readers while current readers drain.
constexpr std::uint32_t kClosed = kWriting | kPublished;
static_assert(std::atomic<std::uint32_t>::is_always_lock_free &&
              std::atomic<std::uint64_t>::is_always_lock_free);
/// Number of low publication bits reserved for a flattened range index.
constexpr unsigned location_bits = std::numeric_limits<std::uint8_t>::digits;
/// Reserved location that makes an edited frame undiscoverable without changing its order.
constexpr std::uint32_t hidden_location = std::numeric_limits<std::uint8_t>::max();
static_assert(kDmaSlots * kRanges <= hidden_location);

/// Packs original frame order and physical range location into one atomic value.
constexpr std::uint64_t publication(std::uint64_t order, std::uint32_t location) noexcept {
  return (order << location_bits) | location;
}

/// Extracts the original frame order independently of edits and visibility.
constexpr std::uint64_t publication_order(std::uint64_t value) noexcept {
  return value >> location_bits;
}

/// Extracts the flattened range index or hidden-location marker.
constexpr std::uint32_t publication_location(std::uint64_t value) noexcept {
  return static_cast<std::uint32_t>(value & hidden_location);
}

/// Suppresses clean discovery while retaining the original publication order.
constexpr std::uint64_t hidden_publication(std::uint64_t value) noexcept {
  return value | hidden_location;
}

/// Checks arena epoch, bounded slot and range indices and a nonzero generation.
constexpr bool valid_ticket(const DmaTicket& ticket, std::uint64_t epoch) noexcept {
  return ticket.epoch == epoch && ticket.slot < kDmaSlots && ticket.range < kRanges &&
         ticket.generation;
}

/// Coordinates access and publication for one bounded region of a shared slot.
struct Range final {
  /// Atomically combines reader count with write and publication state.
  std::atomic<std::uint32_t> state{};
  /// Associates this range with its original publication order and discovery status.
  std::atomic<std::uint64_t> publication{};
  /// Shared futex sequence used to wake the exclusive editor after reader release.
  alignas(4) std::uint32_t changed{};
  /// Describes the exact ticket, request and byte interval currently assigned.
  DmaGrant grant{};
  /// Associates a conversion destination with capture ingress without competing for latest-frame
  /// selection. The CUDA request has no producer epoch.
  std::uint64_t paired_epoch{};

  /// Advances the range signal and wakes a waiting editor across process boundaries.
  void WakeEditor() noexcept {
    std::atomic_ref(changed).fetch_add(1, std::memory_order_release);
    static_cast<void>(::syscall(SYS_futex, &changed, FUTEX_WAKE, 1));
  }

  /// Drops one read and wakes an exclusive editor when the last reader leaves.
  void ReleaseReader() noexcept {
    if (state.fetch_sub(1, std::memory_order_release) == kClosed + 1)
      WakeEditor();
  }
};

/// Tests whether a group fits one slot before changing any physical grant. Keep ranges pinned until
/// every member has both storage and a free record.
struct SlotLayout {
  /// Represents a half-open occupied byte interval within a slot.
  struct Span {
    /// First occupied byte relative to the slot base.
    unsigned first;
    /// First byte after the padded reservation.
    unsigned end;

    /// Builds the occupied bounds from the grant offset and padded byte count.
    static Span occupied(const DmaGrant& grant) noexcept {
      return {grant.offset, grant.offset + grant.request.padded_bytes};
    }

    /// Checks whether a proposed padded byte interval intersects this reservation.
    bool overlaps(unsigned offset, const DmaRequest& request) const noexcept {
      return offset < end && first < offset + request.padded_bytes;
    }

    /// Rounds the current interval's end up to the next permitted request alignment.
    unsigned next(const DmaRequest& request) const noexcept {
      const auto alignment = request.placement_alignment();
      return (end + alignment - 1) & ~(alignment - 1);
    }
  };

  /// Stores the bounded set of occupied and tentatively placed intervals.
  std::array<Span, kRanges> ranges;
  /// Number of range records consumed by the trial.
  unsigned used{};

  /// Finds an aligned gap and consumes one record only when the padded request fits.
  bool place(const DmaRequest& request, unsigned& offset) noexcept {
    if (used == kRanges)
      return false;
    offset = 0;
    for (;;) {
      const auto previous = offset;
      for (unsigned i = 0; i < used; ++i)
        if (ranges[i].overlaps(offset, request))
          offset = ranges[i].next(request);
      if (offset > kDmaSlotBytes - request.padded_bytes)
        return false;
      if (offset == previous)
        break;
    }
    ranges[used++] = {offset, offset + request.padded_bytes};
    return true;
  }
};

/// Groups independent range records under one stable physical slot index.
struct alignas(64) Slot final {
  /// Tracks access and publication independently for each suballocation.
  std::array<Range, kRanges> ranges{};
  /// Identifies a retained generation carried across capture reservations or the no-range sentinel.
  unsigned carried = kRanges;

  /// Checks whether the carried range remains occupied beyond an optional transient reader count.
  bool occupied_carry(unsigned transient = 0) const noexcept {
    if (carried == kRanges)
      return false;
    const auto state = ranges[carried].state.load(std::memory_order_acquire);
    return state > kPublished + transient;
  }
};

// The sealed shared file contains control only. A dead writer leaves an
// inaccessible grant, never a timeout-based transfer to another process.
/// Shares allocation identity, range arbitration and controller budgets across process and context
/// mappings.
struct Control final {
  /// Requires the mapped control file to describe the exact physical arena.
  DmaBacking backing{};
  /// Maps persistent drive identities to the shared controller budget indices.
  std::array<std::array<std::uint8_t, 32>, DeviceDmaPool::kControllers> controllers{};
  /// Tracks reserved queue depth and bytes by physical controller.
  DeviceDmaPool::DiskLoads outstanding{};
  /// Allocates monotonically increasing identifiers for tickets and producer changes.
  std::atomic<std::uint64_t> generation{};
  /// Packs the newest producer publication order and range location.
  std::atomic<std::uint64_t> latest{};
  /// Identifies the active capture producer epoch for publication filtering.
  std::atomic<std::uint64_t> producer{};
  /// Latches the first shared CUDA failure and disables reuse in every mapping.
  std::atomic<std::uint32_t> failure{};
  /// Shared sequence for waiting on deferred callback drainage.
  alignas(4) std::uint32_t changed{};
  /// Shared sequence changed whenever capacity waiters should retry.
  alignas(4) std::uint32_t progress{};
  /// Futex gate serializing range admission and controller accounting.
  alignas(4) std::uint32_t admission{};

  /// Seals the gate against new admission and wakes every blocked contender.
  void CloseAdmission() noexcept {
    std::atomic_ref(admission).store(3);
    static_cast<void>(
        ::syscall(SYS_futex, &admission, FUTEX_WAKE, std::numeric_limits<int>::max()));
  }

  /// Counts registered progress waiters to avoid unnecessary futex wake operations.
  std::atomic<std::uint32_t> waiting{};

  /// Advances the progress sequence and wakes registered capacity waiters.
  void WakeProgress() noexcept {
    std::atomic_ref(progress).fetch_add(1);
    if (!waiting.load())
      return;
    static_cast<void>(::syscall(SYS_futex, &progress, FUTEX_WAKE, std::numeric_limits<int>::max()));
  }

  /// Advances the drain sequence and wakes all owners awaiting callback return.
  void WakeDrain() noexcept {
    std::atomic_ref(changed).fetch_add(1, std::memory_order_release);
    static_cast<void>(::syscall(SYS_futex, &changed, FUTEX_WAKE, std::numeric_limits<int>::max()));
  }

  /// Number of physical windows withheld from background allocation for capture.
  std::atomic<std::uint32_t> capture_windows{};
  /// Number of callback records protected from ordinary consumer demand.
  std::atomic<unsigned> capture_callbacks{};
  /// Limits independently retained physical slots during capture.
  unsigned independent_limit{};
  /// Counts independently charged readers per physical slot.
  std::array<std::atomic<unsigned>, kDmaSlots> retained{};
  /// Orders ordinary and capture slots for admission without relocating any live ticket.
  std::array<unsigned, kDmaSlots> placement = [] {
    std::array<unsigned, kDmaSlots> order{};
    for (unsigned i = 0; i < kDmaSlots; ++i)
      order[i] = i;
    return order;
  }();
  /// Contains the physical range records addressed by ticket slot indices.
  std::array<Slot, kDmaSlots> slots{};
};

/// Serializes shared admission scans while leaving physical callbacks and releases independent.
struct AdmissionGuard final {
  /// Selects whether contention should block the requesting thread.
  enum class Mode {
    /// Waits on the shared gate until acquired or permanently closed.
    Wait,
    /// Attempts the uncontended claim once before returning to the caller.
    Try
  };
  /// Borrows the shared control containing the admission gate.
  Control& owner;
  /// Shows whether this guard acquired and still owns the gate.
  bool held{};
  /// Retains access to optional admission timing callbacks during the guarded operation.
  const SliceObservation& observer;
  /// Monotonic timestamp taken before the first claim when observation is enabled.
  SliceObservation::Clock::time_point before{};
  /// Monotonic timestamp marking successful entry to the admission section.
  SliceObservation::Clock::time_point acquired{};

  /// Claims admission according to the requested wait policy and closes the gate on fatal wait
  /// errors.
  explicit AdmissionGuard(Control& control, const SliceObservation& observation,
                          Mode mode = Mode::Wait) noexcept
      : owner(control), observer(observation) {
    if (observer.report)
      before = SliceObservation::Clock::now();
    auto word = std::atomic_ref(owner.admission);
    std::uint32_t observed = 0;
    if (word.compare_exchange_strong(observed, 1)) {
      held = true;
      if (observer.report)
        acquired = SliceObservation::Clock::now();
      return;
    }
    if (mode == Mode::Try)
      return;
    for (;;) {
      if (observed == 3)
        return;
      if (!word.compare_exchange_strong(observed, 2))
        continue;
      if (!observed) {
        held = true;
        if (observer.report)
          acquired = SliceObservation::Clock::now();
        return;
      }
      if (::syscall(SYS_futex, &owner.admission, FUTEX_WAIT, 2, nullptr) < 0 && errno != EINTR &&
          errno != EAGAIN) {
        owner.CloseAdmission();
        owner.WakeProgress();
        return;
      }
      observed = word.load();
    }
  }

  /// Releases a held admission gate on every scope exit.
  ~AdmissionGuard() { Release(); }

  /// Unlocks once, wakes a contender if needed and reports timings outside the gate.
  void Release() noexcept {
    if (!held)
      return;
    held = false;
    auto word = std::atomic_ref(owner.admission);
    std::uint32_t prior = 1;
    if (!word.compare_exchange_strong(prior, 0) && prior == 2 &&
        word.compare_exchange_strong(prior, 0))
      static_cast<void>(::syscall(SYS_futex, &owner.admission, FUTEX_WAKE, 1));
    if (observer.report) {
      const auto released = SliceObservation::Clock::now();
      observer.emit(SliceObservation::Event::AdmissionWait, nullptr, acquired - before);
      observer.emit(SliceObservation::Event::AdmissionHold, nullptr, released - acquired);
      observer.emit(SliceObservation::Event::ObserverDelay, nullptr,
                    SliceObservation::Clock::now() - released);
    }
  }
};

/// Claims a read only on an open publication whose reader count has room.
bool acquire_reader(Range& range) noexcept {
  auto value = range.state.load(std::memory_order_acquire);
  while ((value & ~kReaders) == kPublished && (value & kReaders) != kReaders) {
    if (range.state.compare_exchange_weak(value, value + 1, std::memory_order_acquire))
      return true;
  }
  return false;
}

/// Returns an owned close-on-exec descriptor above standard I/O or raises the system error.
ScopedFd duplicate(int descriptor) {
  ScopedFd result(::fcntl(descriptor, F_DUPFD_CLOEXEC, 3));
  if (result.get() < 0)
    throw std::system_error(errno, std::generic_category(), "duplicate DMA handle");
  return result;
}
}  // namespace

detail::DmaReceiptWatch::DmaReceiptWatch(const char* path)
    : changes_(::inotify_init1(IN_CLOEXEC | IN_NONBLOCK)) {
  if (::inotify_add_watch(changes_.get(), path,
                          IN_ATTRIB | IN_DELETE_SELF | IN_MOVE_SELF | IN_MODIFY | IN_DONT_FOLLOW) <
      0)
    throw std::system_error(errno, std::generic_category(), "observe DMA exporter");
}

bool detail::DmaReceiptWatch::changed() const noexcept {
  pollfd event{descriptor(), POLLIN, 0};
  return ::poll(&event, 1, 0) != 0;
}

DmaVisibility::DmaVisibility(int device) {
  int ordering{}, visibility{};
  ensure_cuda_driver_ok(
      cuDeviceGetAttribute(&ordering, CU_DEVICE_ATTRIBUTE_GPU_DIRECT_RDMA_WRITES_ORDERING, device),
      "DMA write ordering");
  flush_ = ordering < CU_GPU_DIRECT_RDMA_WRITES_ORDERING_OWNER;
  if (flush_) {
    ensure_cuda_driver_ok(
        cuDeviceGetAttribute(&visibility, CU_DEVICE_ATTRIBUTE_GPU_DIRECT_RDMA_FLUSH_WRITES_OPTIONS,
                             device),
        "DMA flush options");
    if (!(visibility & CU_FLUSH_GPU_DIRECT_RDMA_WRITES_OPTION_HOST))
      throw std::runtime_error("no supported external DMA visibility operation");
  }
}

void DmaVisibility::AfterCompletion() const {
  if (flush_)
    ensure_cuda_driver_ok(
        cuFlushGPUDirectRDMAWrites(CU_FLUSH_GPU_DIRECT_RDMA_WRITES_TARGET_CURRENT_CTX,
                                   CU_FLUSH_GPU_DIRECT_RDMA_WRITES_TO_OWNER),
        "make external DMA writes visible");
}

std::uint32_t DmaRequest::placement_alignment() const noexcept {
  return std::max(alignment, view.shape.element_bytes());
}

bool DmaRequest::valid() const noexcept {
  if (!padded_bytes || padded_bytes > kDmaSlotBytes || !std::has_single_bit(alignment) ||
      kDmaSlotBytes % alignment || padded_bytes % alignment || !view.fits(padded_bytes) ||
      view.offset % placement_alignment() || !key.useful_bytes || key.useful_bytes > padded_bytes ||
      !key.generation || key.extent > std::numeric_limits<std::uint64_t>::max() - padded_bytes)
    return false;
  const auto& shape = view.shape;
  const auto plane = std::uint64_t{shape.width} * shape.height * shape.element_bytes();
  const auto useful =
      shape.layout == SourceLayout::Nv12
          ? plane + plane / 2
          : (shape.layout == SourceLayout::Packed || shape.layout == SourceLayout::Planar
                 ? plane * 3
                 : plane);
  if (useful > key.useful_bytes)
    return false;
  if (cache &&
      (std::ranges::all_of(key.object, [](auto byte) { return byte == 0; }) || producer_epoch))
    return false;
  switch (producer) {
    case DmaProducer::File:
    case DmaProducer::RawRegion:
      return alignment >= 4096 && !(key.extent % alignment) && !producer_epoch;
    case DmaProducer::Capture:
    case DmaProducer::Desktop:
      return !cache;
    case DmaProducer::Cuda:
      return true;
  }
  return false;
}

/// Coordinates one context's mapped pool, callback capacity and shared failure propagation.
struct DeviceDmaPool::State final {
  /// Represents all deferred callback records returned and available for use.
  static constexpr EventMask kAllEvents = std::numeric_limits<EventMask>::max();

  /// Retains everything a stream callback needs to finish one submitted ticket.
  struct Pending final {
    /// Synchronizes callback return with shutdown and record reuse.
    std::mutex returning;
    /// References the live local pool until callback completion or shutdown detachment.
    State* owner{};
    /// Identifies the exact generation to retire when the stream returns.
    DmaTicket ticket{};
    /// Determines whether completion releases a reader or publishes a write or edit.
    Lease::Kind kind{};
    /// Records whether callback return must drop an independent slot charge.
    bool retained{};
    /// Indexes the callback capacity bit returned on successful settlement.
    std::uint8_t event{};
    /// Supplies producer completion and visibility facts to the retirement path.
    DmaCompletion completion{};
    /// Pins host registration until an issuer or shutdown can safely destroy it.
    std::shared_ptr<const void> registration;
  };

  /// Keeps shared control, parent backing and callback records together through terminal retention.
  struct Retirement final {
    /// Owns the size-sealed descriptor used to share range control.
    ScopedFd shared;
    /// Keeps the process mapping reachable for late retirement operations.
    Control* control{};
    /// Pins the underlying pool when this state represents an imported context.
    std::shared_ptr<State> physical_parent;
    /// Provides one stable callback record per reserved completion bit.
    std::array<Pending, kDeferredCapacity> pending{};
  };

  /// Optional observer of this context's admission, transfers and retirement.
  SliceObservation observer;
  /// Records the exporter identity and capacity selected during pool creation.
  DmaCapability facts;
  /// Owns this context's physical mapping and terminal admission status.
  DeviceDmaBuffer buffer;
  /// Shares callback dependencies with the terminal buffer if normal release fails.
  std::shared_ptr<Retirement> retirement = std::make_shared<Retirement>();
  /// Borrows the shared range table while this local pool is open.
  Control* control{};
  /// CUDA context required for final-stream retirement callbacks.
  CUcontext event_context{};
  /// Tracks currently claimable callback records in a single atomic bitmap.
  std::atomic<EventMask> available_events{kAllEvents};
  /// Suppresses repeated physical teardown after the first close attempt.
  bool closed{};
  /// Detects changes to the admitted exporter's live version file.
  std::optional<detail::DmaReceiptWatch> changes;
  /// Interrupts the exporter watch during ordinary shutdown.
  ScopedFd stop_watch;
  /// Propagates exporter withdrawal to every mapping of the shared arena.
  std::jthread watch;

  /// Fails exporter-backed admission on a missing or changed receipt and checks shared
  /// availability.
  bool Current() noexcept {
    if (buffer.backing().kind == SourceBacking::ExporterDmaBuf && (!changes || changes->changed()))
      Fail(cudaErrorInvalidDevice);
    return Available();
  }

  /// Revalidates the exporter under an active change watch before starting revocation monitoring.
  void Observe() {
    changes.emplace(dma_exporter_version);
    stop_watch.reset(::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK));
    if (stop_watch.get() < 0)
      throw std::runtime_error("cannot observe DMA exporter");
    const auto live = inspect_dma_exporter(buffer.context().device());
    if (live.state != DmaState::CheckPending)
      throw std::runtime_error("DMA allocation recheck refused: " + live.reason);
    if (live.identity != facts.identity) {
      std::string changed;
      reflection::visit_materialized_members<DmaIdentity>(
          [&]<class Declaration>(const auto& field) {
            const auto& before = facts.identity.*Declaration::pointer;
            const auto& after = live.identity.*Declaration::pointer;
            if (before == after)
              return;
            changed += ' ' + std::string(field.member_name);
            if constexpr (std::is_same_v<std::remove_cvref_t<decltype(before)>, std::string>)
              changed += " [" + before + " -> " + after + ']';
          });
      throw std::runtime_error("DMA identity changed during allocation:" + changed);
    }
    if (!Current())
      throw std::runtime_error("DMA exporter withdrawn during allocation");
    watch = std::jthread([this] {
      pollfd events[] = {{changes->descriptor(), POLLIN, 0}, {stop_watch.get(), POLLIN, 0}};
      const int status = mmltk::common::io::poll_descriptors(events);
      if (status < 0 || events[0].revents)
        Fail(cudaErrorInvalidDevice);
    });
  }

  /// Creates or validates sealed shared control, checks arena identity and captures the retirement
  /// context.
  void Start(ScopedFd inherited) {
    const bool owner = inherited.get() < 0;
    auto& shared = retirement->shared;
    if (owner) {
      auto created = common::io::create_sized_memfd("mmltk-dma-control", sizeof(Control));
      const int error =
          created ? common::io::seal_memfd_size(created->get()) : created.error().error;
      if (error)
        throw std::system_error(error, std::generic_category(), "create fixed DMA control file");
      shared = std::move(*created);
    } else {
      shared = std::move(inherited);
    }
    struct stat info{};
    if (::fstat(shared.get(), &info) || info.st_size != sizeof(Control) || !S_ISREG(info.st_mode) ||
        !common::io::has_fixed_memfd_seals(shared.get()))
      throw std::runtime_error("invalid DMA control descriptor");
    void* mapped =
        ::mmap(nullptr, sizeof(Control), PROT_READ | PROT_WRITE, MAP_SHARED, shared.get(), 0);
    if (mapped == MAP_FAILED)
      throw std::system_error(errno, std::generic_category(), "map DMA control");
    auto* layout = static_cast<Control*>(mapped);
    if (owner) {
      std::construct_at(layout);
      layout->backing = buffer.backing();
    }
    if (layout->backing != buffer.backing()) {
      ::munmap(mapped, sizeof(Control));
      throw std::runtime_error("stale DMA control epoch");
    }
    control = retirement->control = layout;
    if (!Available())
      throw std::runtime_error("DMA owner is quarantined");
    CudaContextScope scope({nullptr, nullptr});
    try {
      scope.Run([&] {
        buffer.context().Bind();
        Check(cuCtxGetCurrent(&event_context), "DMA retirement context");
      });
    } catch (...) {
      if (scope.status() != CUDA_SUCCESS)
        Fail(static_cast<cudaError_t>(scope.status()));
      throw;
    }
    if (buffer.backing().kind == SourceBacking::ExporterDmaBuf)
      Observe();
  }

  /// Closes remaining local resources when the final state reference disappears.
  ~State() noexcept { Close(); }

  /// Drains callbacks and stops observation, retaining all dependencies if physical release remains
  /// uncertain.
  bool Close() noexcept {
    if (closed)
      return buffer.available();
    closed = true;
    if (control) {
      for (;;) {
        const auto observed = std::atomic_ref(control->changed).load(std::memory_order_acquire);
        if (!Available() || available_events.load(std::memory_order_acquire) == kAllEvents)
          break;
        if (::syscall(SYS_futex, &control->changed, FUTEX_WAIT, observed, nullptr) < 0 &&
            errno != EINTR && errno != EAGAIN) {
          Fail(cudaErrorUnknown);
          break;
        }
      }
      // Serialize with the callback's final access. Late callbacks see only
      // retained storage and never dereference the departed local owner.
      for (auto& entry : retirement->pending) {
        std::scoped_lock lock(entry.returning);
        entry.owner = nullptr;
        if (Available())
          entry.registration.reset();
      }
    }
    if (watch.joinable()) {
      while (::eventfd_write(stop_watch.get(), 1) < 0 && errno == EINTR) {
      }
      watch.join();
    }
    if (control && !Available())
      Fail(buffer.available() ? static_cast<cudaError_t>(control->failure.load())
                              : buffer.Failure());
    if (!buffer.Close())
      Fail(buffer.Failure());
    if (buffer.available() && (!control || ::munmap(control, sizeof(Control)) == 0)) {
      control = nullptr;
      return true;
    }
    Fail(buffer.Failure());
    buffer.Retain(std::move(retirement));
    return false;
  }

  /// Requires mapped control, no shared failure and an admitting physical buffer.
  bool Available() const noexcept {
    return control && !control->failure.load(std::memory_order_acquire) && buffer.available();
  }

  /// Latches the failure, closes shared admission and wakes blocked owners, waiters and editors.
  void Fail(cudaError_t reason) noexcept {
    std::uint32_t unset = 0;
    const auto failure =
        static_cast<std::uint32_t>(reason == cudaSuccess ? cudaErrorUnknown : reason);
    if (!control && retirement->physical_parent)
      retirement->physical_parent->Fail(reason);
    if (control && control->failure.compare_exchange_strong(unset, failure)) {
      control->CloseAdmission();
      control->WakeDrain();
      control->WakeProgress();
      for (auto& slot : control->slots)
        for (auto& range : slot.ranges)
          range.WakeEditor();
    }
    buffer.Quarantine(static_cast<cudaError_t>(unset ? unset : failure));
  }

  /// Requires a held reader gate and quarantines the pool if acquisition failed.
  [[nodiscard]] bool ReaderAdmitted(const AdmissionGuard& gate) noexcept {
    if (!gate.held)
      Fail(cudaErrorUnknown);
    return gate.held;
  }

  /// Quarantines the pool before propagating a CUDA driver operation failure.
  void Check(CUresult status, const char* operation) {
    if (status == CUDA_SUCCESS)
      return;
    Fail(static_cast<cudaError_t>(status));
    ensure_cuda_driver_ok(status, operation);
  }
  /// Distinguishes callback capacity exhaustion from a concurrent bitmap change.
  enum class EventRefusal {
    /// Claiming the requested records would consume protected capacity.
    Pressure,
    /// Another operation changed the available bitmap and the claim can be retried.
    Contention
  };

  /// Atomically claims the requested number of callback bits while preserving reserved headroom.
  [[nodiscard]] std::expected<EventMask, EventRefusal> ClaimEvents(EventMask& observed,
                                                                   std::size_t count,
                                                                   std::size_t reserved) noexcept {
    if (static_cast<std::size_t>(std::popcount(observed)) < count + reserved)
      return std::unexpected(EventRefusal::Pressure);
    auto remaining = observed;
    for (std::size_t i = 0; i < count; ++i)
      remaining &= remaining - 1;
    if (!available_events.compare_exchange_strong(observed, remaining, std::memory_order_acquire))
      return std::unexpected(EventRefusal::Contention);
    return observed ^ remaining;
  }

  /// Removes one claimed bit and drops its prior registration on the issuing thread.
  [[nodiscard]] std::uint8_t TakeEvent(EventMask& claimed) noexcept {
    const auto index = static_cast<std::uint8_t>(std::countr_zero(claimed));
    claimed &= claimed - 1;
    // ReturnEvent publishes the final access. Tear mappings down on the issuer
    // outside the admission guard and outside the CUDA callback.
    retirement->pending[index].registration.reset();
    return index;
  }

  /// Reserves one callback while protecting producer headroom or returns the capacity sentinel.
  [[nodiscard]] std::uint8_t ReserveEvent(bool producer) noexcept {
    AdmissionGuard gate(*control, observer);
    if (!gate.held)
      return kDeferredCapacity;
    auto slots = available_events.load(std::memory_order_relaxed);
    for (;;) {
      auto claim = ClaimEvents(slots, 1, producer ? 0U : control->capture_callbacks.load());
      if (claim) {
        gate.Release();
        return TakeEvent(*claim);
      }
      if (claim.error() == EventRefusal::Pressure)
        return kDeferredCapacity;
    }
  }

  /// Restores a callback bit and wakes capacity and final drainage waiters.
  void ReturnEvent(std::uint8_t event) noexcept {
    const auto bit = EventMask{1} << event;
    if ((available_events.fetch_or(bit, std::memory_order_release) | bit) == kAllEvents)
      control->WakeDrain();
    control->WakeProgress();
  }

  /// Completes a stream-owned grant and returns its callback credit unless the pool failed.
  static void CUDA_CB Returned(CUstream, CUresult status, void* data) noexcept {
    auto& entry = *static_cast<Pending*>(data);
    std::scoped_lock lock(entry.returning);
    auto* owner = entry.owner;
    if (!owner)
      return;
    if (status != CUDA_SUCCESS)
      owner->Fail(static_cast<cudaError_t>(status));
    else if (owner->Available()) {
      // Drop the charge while this exact range is still pinned. Finish
      // publishes reusability and wakes admission after physical retirement.
      if (entry.retained)
        owner->control->retained[entry.ticket.slot].fetch_sub(1);
      owner->Finish(entry.ticket, entry.kind, &entry.completion);
    }
    entry.owner = nullptr;
    if (owner->Available())
      owner->ReturnEvent(entry.event);
  }

  /// Validates the final stream's context and hands the prepared retirement record to CUDA.
  void Queue(std::uint8_t event, DmaTicket ticket, Lease::Kind kind, bool retained,
             DmaCompletion completion, CUstream stream, std::shared_ptr<const void> registration) {
    auto& entry = retirement->pending[event];
    {
      std::scoped_lock lock(entry.returning);
      entry.registration = std::move(registration);
      entry.owner = this;
      entry.event = event;
      entry.ticket = ticket;
      entry.kind = kind;
      entry.retained = retained;
      entry.completion = completion;
    }
    if (!stream || !Available())
      Check(CUDA_ERROR_INVALID_HANDLE, "missing DMA retirement stream or revoked backing");
    CUcontext actual{};
    Check(cuStreamGetCtx(stream, &actual), "DMA completion context");
    if (!actual || actual != event_context)
      Check(CUDA_ERROR_INVALID_CONTEXT, "foreign DMA completion stream");
    // The callback may finish and another lease may reuse the record before
    // registration returns. Only the callback can release it from here.
    Check(cuStreamAddCallback(stream, Returned, &entry, 0), "enqueue DMA stream retirement");
  }

  /// Resolves a previously validated ticket to its shared physical range record.
  Range& At(DmaTicket ticket) const noexcept {
    return control->slots[ticket.slot].ranges[ticket.range];
  }

  /// Retires reads or publishes settled writes and quarantines inconsistent tickets or completion
  /// evidence.
  void Finish(DmaTicket ticket, Lease::Kind kind, const DmaCompletion* completion,
              DmaGrant* retained = nullptr) noexcept {
    auto& record = At(ticket);
    if (record.grant.ticket != ticket || (completion && !completion->settled())) {
      Fail(cudaErrorUnknown);
      return;
    }
    if (kind == Lease::Kind::Read) {
      observer.emit(SliceObservation::Event::Retired, &record.grant);
      record.ReleaseReader();
      control->WakeProgress();
      return;
    }
    if (!completion && kind == Lease::Kind::Edit) {
      record.state.fetch_and(~kWriting, std::memory_order_release);
      control->WakeProgress();
      return;
    }
    if (completion && kind == Lease::Kind::Edit &&
        (!completion->valid_payload || completion->cancellation_requested)) {
      Fail(cudaErrorUnknown);
      return;
    }
    if (!completion || !completion->valid_payload || completion->cancellation_requested ||
        !Available()) {
      if (completion)
        observer.emit(SliceObservation::Event::Retired, &record.grant);
      record.state.store(0, std::memory_order_release);
      control->WakeProgress();
      return;
    }
    if (!completion->visible) {
      Fail(cudaErrorUnknown);
      return;
    }
    if (completion->presentation_only &&
        (kind != Lease::Kind::Edit || !completion->clean.generation ||
         !completion->provenance.generation)) {
      Fail(cudaErrorUnknown);
      return;
    }
    const auto& request = record.grant.request;
    if (kind == Lease::Kind::Write) {
      const auto& view = request.view;
      const auto initialized = completion->initialized_bytes;
      if (initialized &&
          (view.offset > request.key.useful_bytes ||
           initialized > request.key.useful_bytes - view.offset || initialized > view.bytes)) {
        Fail(cudaErrorInvalidValue);
        return;
      }
      record.grant.initialized_bytes =
          initialized ? initialized : view.dense_bytes(request.key.useful_bytes);
    }
    record.grant.provenance = completion->provenance;
    record.grant.clean = completion->clean;
    if (kind == Lease::Kind::Edit) {
      record.grant.request.cache = false;
      ++record.grant.revision;
      record.grant.ticket.generation = Next();
    }
    // The publication token is the original frame order. Edits only rotate
    // the exact ticket and never compete for latest-frame selection.
    const auto order = kind == Lease::Kind::Edit
                           ? publication_order(record.publication.load(std::memory_order_relaxed))
                           : ticket.generation;
    const auto current = publication(order, ticket.slot * kRanges + ticket.range);
    const bool publish = kind == Lease::Kind::Write && record.grant.request.producer_epoch;
    observer.emit(SliceObservation::Event::Published, &record.grant);
    if (retained)
      *retained = record.grant;
    // The reserved location 255 hides edited bytes while preserving original
    // frame order. Undo can restore clean discovery only if still the latest.
    record.publication.store(completion->presentation_only ? hidden_publication(current) : current,
                             std::memory_order_relaxed);
    // Hold one reader through the latest CAS so eviction cannot race publication.
    record.state.store(kPublished | 1U, std::memory_order_release);
    if (publish) {
      auto previous = control->latest.load(std::memory_order_acquire);
      while (publication_order(previous) < order &&
             !control->latest.compare_exchange_weak(previous, current, std::memory_order_release)) {
      }
    }
    if (!retained)
      record.ReleaseReader();
    control->WakeProgress();
  }

  /// Issues the next shared generation and closes admission on publication-order exhaustion.
  std::uint64_t Next() noexcept {
    const auto value = control->generation.fetch_add(1, std::memory_order_relaxed) + 1;
    if (value > publication_order(std::numeric_limits<std::uint64_t>::max()))
      Fail(cudaErrorUnknown);
    return value;
  }

  /// Searches a slot for aligned capacity and optionally evicts idle publications other than the
  /// latest.
  std::optional<DmaGrant> ReserveSlot(std::uint32_t index, const DmaRequest& request, bool evict,
                                      unsigned offset = 0) {
    auto& slot = control->slots[index];
    std::uint32_t vacant = kRanges;
    const bool full = evict && std::ranges::none_of(slot.ranges, [](const Range& r) {
                        return !r.state.load(std::memory_order_acquire);
                      });
    // At most 16 grants. Never merge adjacent windows, even for a large batch.
    for (;;) {
      bool overlap = false;
      for (std::uint32_t i = 0; i < kRanges; ++i) {
        auto& range = slot.ranges[i];
        auto value = range.state.load(std::memory_order_acquire);
        if (!value) {
          vacant = i;
          continue;
        }
        const auto occupied = SlotLayout::Span::occupied(range.grant);
        const bool crosses = occupied.overlaps(offset, request);
        if (evict && value == kPublished && (crosses || (vacant == kRanges && full)) &&
            range.publication.load(std::memory_order_acquire) !=
                control->latest.load(std::memory_order_acquire) &&
            range.state.compare_exchange_strong(value, kClosed, std::memory_order_acq_rel)) {
          // A completed edit may have replaced the generation before our CAS.
          if (range.publication.load(std::memory_order_acquire) !=
              control->latest.load(std::memory_order_acquire)) {
            if (range.grant.request.cache)
              observer.emit(SliceObservation::Event::Evicted, &range.grant);
            range.state.store(0, std::memory_order_release);
            vacant = i;
            continue;
          }
          range.state.store(kPublished, std::memory_order_release);
        }
        if (crosses) {
          offset = occupied.next(request);
          if (offset > kDmaSlotBytes - request.padded_bytes)
            return {};
          overlap = true;
        }
      }
      if (!overlap)
        break;
    }
    if (vacant == kRanges)
      return {};
    auto& range = slot.ranges[vacant];
    const auto generation = Next();
    if (!Available() ||
        (request.producer_epoch &&
         request.producer_epoch != control->producer.load(std::memory_order_acquire)))
      return {};
    slot.carried = kRanges;
    range.paired_epoch = 0;
    range.grant = {{buffer.backing().epoch, generation, index, vacant}, request, offset, 0};
    range.state.store(kWriting, std::memory_order_release);
    return range.grant;
  }
};

DeviceDmaPool::DeviceDmaPool(int ordinal, DmaCapability facts, const DmaBacking* backing,
                             ScopedFd dma, ScopedFd control, const DeviceContext* context,
                             std::shared_ptr<State> parent)
    : state_(std::make_shared<State>()) {
  state_->retirement->physical_parent = std::move(parent);
  try {
    try {
      state_->buffer.Open(ordinal, facts, backing, std::move(dma), context);
    } catch (const CudaError& error) {
      if (error.shared_failure())
        state_->Fail(error.status());
      throw;
    }
  } catch (const std::exception& error) {
    // Only the founding owner may choose a compatibility allocation, before
    // sharing a control page or accepting a grant. Uncertain retirement,
    // a failed child import or later revocation is terminal.
    if (backing || facts.state != DmaState::CheckPending || !state_->Close())
      throw;
    facts.state = DmaState::Refused;
    facts.reason = std::string("source exporter setup failed: ") + error.what();
    state_ = std::make_shared<State>();
    state_->buffer.Open(ordinal, facts, nullptr, {}, context);
  }
  facts.resident_bytes = state_->buffer.backing().resident_bytes;
  state_->facts = std::move(facts);
  state_->Start(std::move(control));
}

DeviceDmaPool::~DeviceDmaPool() = default;

bool DeviceDmaPool::Settle() noexcept {
  if (state_.use_count() != 1) {
    Quarantine();
    return false;
  }
  return state_->Close();
}

const DmaBacking& DeviceDmaPool::backing() const noexcept {
  return state_->buffer.backing();
}

std::uint32_t DeviceDmaPool::SharedFailure() const noexcept {
  return state_->control ? state_->control->failure.load(std::memory_order_acquire) : 0;
}

DmaCapability DeviceDmaPool::capability() const {
  auto result = state_->facts;
  if (!available()) {
    result.state = DmaState::Revoked;
    result.reason = "physical DMA retirement uncertain, error " + std::to_string(SharedFailure());
  }
  return result;
}

DmaCapability DeviceDmaPool::Recheck() {
  if (available() && backing().kind == SourceBacking::ExporterDmaBuf) {
    const auto live = inspect_dma_exporter(context().device());
    if (live.state != DmaState::CheckPending || live.identity != state_->facts.identity)
      Quarantine(cudaErrorInvalidDevice);
  }
  return capability();
}

bool DeviceDmaPool::available() const noexcept {
  return state_->Available();
}

void DeviceDmaPool::Quarantine(cudaError_t failure) noexcept {
  state_->Fail(failure);
}

int DeviceDmaPool::ControlDescriptor() const noexcept {
  return state_->retirement->shared.get();
}

int DeviceDmaPool::revocation_fd() const noexcept {
  return state_->changes ? state_->changes->descriptor() : -1;
}

std::uint32_t DeviceDmaPool::progress() const noexcept {
  return std::atomic_ref(state_->control->progress).load(std::memory_order_acquire);
}

bool DeviceDmaPool::WaitProgress(std::uint32_t observed, std::stop_token stop) const {
  auto& control = *state_->control;

  /// Balances the shared waiter count across cancellation, progress and error exits.
  struct Waiter {
    /// References the control whose progress sequence this wait observes.
    Control& owner;

    /// Removes the caller from the registered wake population.
    ~Waiter() { owner.waiting.fetch_sub(1); }
  };

  control.waiting.fetch_add(1);
  Waiter waiter{control};
  std::stop_callback wake(stop, [&control] { control.WakeProgress(); });
  while (available() && !stop.stop_requested() &&
         std::atomic_ref(control.progress).load() == observed)
    if (::syscall(SYS_futex, &control.progress, FUTEX_WAIT, observed, nullptr) < 0 &&
        errno != EINTR && errno != EAGAIN)
      throw std::system_error(errno, std::generic_category(), "wait for DMA capacity");
  return available() && !stop.stop_requested();
}

int DeviceDmaPool::registration_fd() const {
  if (backing().kind != SourceBacking::ExporterDmaBuf)
    throw std::runtime_error("CUDA source storage has no DMA-BUF exporter: " +
                             state_->facts.reason);
  return ShareDescriptor();
}

int DeviceDmaPool::TryShareDescriptor() const noexcept {
  return state_->Current() ? state_->buffer.descriptor() : -1;
}

int DeviceDmaPool::ShareDescriptor() const {
  const int descriptor = TryShareDescriptor();
  if (descriptor < 0)
    throw std::runtime_error("DMA registration after revocation");
  return descriptor;
}

const DeviceContext& DeviceDmaPool::context() const {
  return state_->buffer.context();
}

bool DeviceDmaPool::current_context() const noexcept {
  CUcontext actual{};
  return cuCtxGetCurrent(&actual) == CUDA_SUCCESS && actual && actual == state_->event_context;
}

unsigned DeviceDmaPool::RegisterDrive(std::array<std::uint8_t, 32> identity) {
  auto& shared = *state_->control;
  AdmissionGuard guard(shared, state_->observer);
  if (!guard.held || !available() || identity == decltype(identity){})
    throw std::runtime_error("disk controller admission unavailable");
  for (unsigned drive = 0; drive < kControllers; ++drive) {
    auto& current = shared.controllers[drive];
    if (current == decltype(identity){})
      current = identity;
    if (current == identity)
      return drive;
  }
  throw std::runtime_error("disk DMA application controller limit exceeded");
}

bool DeviceDmaPool::TryCharge(const DiskLoads& requested) {
  auto& shared = *state_->control;
  AdmissionGuard guard(shared, state_->observer);
  if (!guard.held || !available())
    throw std::runtime_error("disk DMA budget revoked");
  for (unsigned i = 0; i < kControllers; ++i) {
    constexpr unsigned depth = 32, bytes = depth * (4U << 20);
    const auto& next = requested[i];
    if (next.depth > depth || next.bytes > bytes)
      throw std::invalid_argument("disk DMA wave exceeds controller budget");
    const auto& used = shared.outstanding[i];
    if (next.depth > depth - used.depth || next.bytes > bytes - used.bytes)
      return false;
  }
  for (unsigned i = 0; i < kControllers; ++i) {
    shared.outstanding[i].depth += requested[i].depth;
    shared.outstanding[i].bytes += requested[i].bytes;
  }
  return true;
}

void DeviceDmaPool::ReturnCharge(const DiskLoads& load) noexcept {
  auto& shared = *state_->control;
  {
    AdmissionGuard guard(shared, state_->observer);
    if (!guard.held) {
      Quarantine();
      return;
    }
    for (unsigned i = 0; i < kControllers; ++i) {
      auto& used = shared.outstanding[i];
      if (load[i].depth > used.depth || load[i].bytes > used.bytes) {
        Quarantine();
        return;
      }
      used.depth -= load[i].depth;
      used.bytes -= load[i].bytes;
    }
  }
  shared.WakeProgress();
}

void DeviceDmaPool::PrepareGdr() {
  if (!state_->Current())
    throw std::runtime_error("GDRCopy preparation after source revocation");
  try {
    if (state_->buffer.PrepareGdr())
      state_->observer.emit(SliceObservation::Event::GdrPinned);
  } catch (...) {
    if (!state_->buffer.available())
      Quarantine(state_->buffer.Failure());
    throw;
  }
}

/// Retains the peer endpoints and tracks a single publication through receiver acknowledgment.
struct DeviceDmaPool::PeerWriter::Mapping final {
  /// Pins the source pool and its issuing CUDA context.
  std::shared_ptr<State> sender;
  /// Pins the destination pool supplying local grants and observation ordering.
  std::shared_ptr<State> receiver;
  /// Owns the sender's write mapping of receiver memory.
  DeviceDmaBuffer foreign;
  /// Receiver-visible address of the publication generation word.
  CUdeviceptr local_tail{};
  /// Sender-visible alias of the destination generation word.
  CUdeviceptr remote_tail{};
  /// Sender address for the currently authorized destination interval.
  CUdeviceptr payload{};
  /// Maximum byte extent authorized for this remote write.
  std::uint32_t bytes{};
  /// Generation marker awaiting observation, zero between publications.
  std::uint64_t turn{};
  /// Sender stream responsible for payload and generation publication.
  CUstream issuing{};
  /// Destination stream responsible for observing that publication.
  CUstream receiving{};
  /// Borrowed receiver event kept unchanged through acknowledgment.
  CUevent completion{};
  /// Prevents further publication after explicit mapping shutdown.
  bool closed{};
};

std::uint32_t DeviceDmaPool::WriteOffset(const Lease& lease, CUdeviceptr address,
                                         std::uint32_t bytes) const {
  const auto& grant = lease.grant_;
  if (!state_->Current() || lease.state_ != state_ || !lease.submitted_ ||
      lease.kind_ == Lease::Kind::Read)
    throw std::runtime_error("external write requires a live exclusive submitted grant");
  const auto base =
      state_->buffer.Address(grant.ticket.slot, grant.offset, grant.request.padded_bytes,
                             grant.request.placement_alignment());
  if (!base || address < base || address - base >= grant.request.padded_bytes ||
      !grant.contains(static_cast<std::uint32_t>(address - base), bytes))
    throw std::runtime_error("external write exceeds the submitted grant");
  return grant.arena_offset() + static_cast<std::uint32_t>(address - base);
}

DeviceDmaPool::PeerWriter::PeerWriter(DeviceDmaPool& source, DeviceDmaPool& destination)
    : mapping_(std::make_unique<Mapping>()) {
  auto& map = *mapping_;
  const auto from = source.Recheck(), to = destination.Recheck();
  if (from.state != DmaState::CheckPending || to.state != DmaState::CheckPending ||
      from.identity.gpu_uuid == to.identity.gpu_uuid || from.identity.boot != to.identity.boot ||
      from.identity.package != to.identity.package ||
      from.identity.runtime != to.identity.runtime || !destination.current_context())
    throw std::runtime_error("peer publication requires two verified local exporters");
  map.sender = source.state_;
  map.receiver = destination.state_;
  qualify_peer_publication(source.context().device(), destination.context().device());
  if (source.Recheck() != from || destination.Recheck() != to || !map.sender->Current() ||
      !map.receiver->Current())
    throw std::runtime_error("peer qualification changed during CHECK");
  try {
    map.foreign.Open(source.context().device(), from, &destination.backing(),
                     duplicate(destination.ShareDescriptor()), &source.context(), true);
    if (map.foreign.backing() != destination.backing() || !current())
      throw std::runtime_error("peer publication backing changed during import");
  } catch (...) {
    if (!map.foreign.Close())
      Quarantine();
    throw;
  }
}

bool DeviceDmaPool::PeerWriter::current() const noexcept {
  return !mapping_->closed && mapping_->sender->Current() && mapping_->receiver->Current() &&
         mapping_->foreign.available();
}

CUdeviceptr DeviceDmaPool::PeerWriter::Begin(const Lease& lease, CUdeviceptr local,
                                             std::uint32_t bytes, CUstream destination) {
  auto& map = *mapping_;
  const auto& grant = lease.grant_;
  const auto& ticket = grant.ticket;
  CUcontext context{};
  if (!current() || map.turn || !destination || !lease.submitted_ || lease.state_ != map.receiver ||
      lease.kind_ == Lease::Kind::Read || cuCtxGetCurrent(&context) != CUDA_SUCCESS ||
      context != map.receiver->event_context || !valid_ticket(ticket, map.foreign.backing().epoch))
    throw std::runtime_error("peer publication requires a live exclusive receiver grant");
  const auto base = map.receiver->buffer.Address(
      ticket.slot, grant.offset, grant.request.padded_bytes, grant.request.placement_alignment());
  if (!base || local < base || local - base >= grant.request.padded_bytes ||
      !grant.contains(static_cast<std::uint32_t>(local - base), bytes))
    throw std::runtime_error("peer publication outside receiver grant");
  const auto payload = map.foreign.Address(
      ticket.slot, grant.offset + static_cast<std::uint32_t>(local - base), bytes, 1);
  const auto index = ticket.slot * kRanges + ticket.range;
  map.local_tail = map.receiver->buffer.PublicationWord(index);
  map.remote_tail = map.foreign.PublicationWord(index);
  if (!payload || !map.local_tail || !map.remote_tail)
    throw std::runtime_error("missing bounded peer control storage");
  // The destination stream precedes the foreign writer. A failed or stale
  // generation can never satisfy this turn, even on a retried private edit.
  ensure_cuda_driver_ok(cuMemsetD32Async(map.local_tail, 0, 2, destination),
                        "initialize peer acknowledgment");
  map.receiving = destination;
  map.payload = payload;
  map.bytes = bytes;
  map.turn = ticket.generation;
  return payload;
}

void DeviceDmaPool::PeerWriter::WriteRows(const Lease& source, std::uint32_t offset,
                                          std::uint32_t pitch, std::uint32_t row_bytes,
                                          std::uint32_t rows, CUstream stream) {
  const auto& map = *mapping_;
  const auto& grant = source.grant_;
  const std::uint64_t extent = rows ? std::uint64_t{rows - 1} * pitch + row_bytes : 0;
  CUcontext context{};
  if (!current() || !map.turn || map.issuing || !stream || !source.submitted_ ||
      source.kind_ != Lease::Kind::Read || source.state_ != map.sender || !rows || !row_bytes ||
      pitch < row_bytes || offset >= map.bytes || extent > map.bytes - offset ||
      extent + offset > grant.initialized_bytes || cuCtxGetCurrent(&context) != CUDA_SUCCESS ||
      context != map.sender->event_context)
    throw std::runtime_error("peer rectangle exceeds the scoped initialized source or destination");
  const auto start = grant.request.view.offset;
  if (!grant.contains(start, static_cast<std::uint32_t>(extent + offset)))
    throw std::runtime_error("peer rectangle exceeds physical coverage");
  const auto input = map.sender->buffer.Address(grant.ticket.slot, grant.offset + start + offset,
                                                static_cast<std::uint32_t>(extent), 1);
  ensure_cuda_ok(ncclMmltkWriteRectangle(reinterpret_cast<const std::uint8_t*>(input),
                                         reinterpret_cast<std::uint8_t*>(map.payload + offset),
                                         pitch, row_bytes, rows, stream),
                 "write producer-known peer rectangle");
}

void DeviceDmaPool::PeerWriter::Publish(CUstream source) {
  auto& map = *mapping_;
  CUcontext context{};
  if (!current() || !map.turn || !source || map.issuing ||
      cuCtxGetCurrent(&context) != CUDA_SUCCESS || context != map.sender->event_context)
    throw std::runtime_error("peer publication on unadmitted stream");
  ensure_cuda_ok(
      ncclMmltkWriteTail(reinterpret_cast<std::uint64_t*>(map.remote_tail), map.turn, source),
      "publish peer generation");
  const auto event = map.foreign.PublicationEvent();
  ensure_cuda_driver_ok(cuEventRecord(event, source), "record peer payload and epoch");
  map.issuing = source;
}

void DeviceDmaPool::PeerWriter::Observe(CUstream destination, CUevent completion) {
  auto& map = *mapping_;
  CUcontext context{};
  if (!current() || !map.turn || !map.issuing || map.completion || !completion ||
      map.receiving != destination || cuCtxGetCurrent(&context) != CUDA_SUCCESS ||
      context != map.receiver->event_context)
    throw std::runtime_error("invalid peer observation stream or generation");
  auto* observed = map.foreign.PublicationObservation();
  ensure_cuda_driver_ok(cuStreamWaitEvent(destination, map.foreign.PublicationEvent(), 0),
                        "join peer payload and epoch");
  ensure_cuda_driver_ok(cuMemcpyDtoHAsync(observed, map.local_tail, sizeof(*observed), destination),
                        "observe local peer generation");
  ensure_cuda_driver_ok(cuEventRecord(completion, destination), "record peer observation");
  map.completion = completion;
}

void DeviceDmaPool::PeerWriter::Acknowledge() {
  auto& map = *mapping_;
  CUcontext context{};
  if (!current() || !map.turn || !map.completion || cuCtxGetCurrent(&context) != CUDA_SUCCESS ||
      context != map.receiver->event_context)
    throw std::runtime_error("peer receiver lost publication authority");
  ensure_cuda_driver_ok(cuEventQuery(map.completion),
                        "peer observation must settle before acknowledgment");
  if (*map.foreign.PublicationObservation() != map.turn || !current())
    throw std::runtime_error("stale or withdrawn peer publication");
  DiscardSettled();
}

void DeviceDmaPool::PeerWriter::DiscardSettled() noexcept {
  mapping_->turn = 0;
  mapping_->issuing = nullptr;
  mapping_->receiving = nullptr;
  mapping_->completion = nullptr;
}

void DeviceDmaPool::PeerWriter::Quarantine() noexcept {
  auto& map = *mapping_;
  map.sender->Fail(cudaErrorUnknown);
  map.receiver->Fail(cudaErrorUnknown);
  map.foreign.Quarantine(cudaErrorUnknown);
}

bool DeviceDmaPool::PeerWriter::Close() noexcept {
  auto& map = *mapping_;
  if (map.turn || !map.foreign.Close()) {
    Quarantine();
    return false;
  }
  map.closed = true;
  return true;
}

DeviceDmaPool::PeerWriter::~PeerWriter() noexcept {
  static_cast<void>(Close());
}

std::unique_ptr<DeviceDmaPool> DeviceDmaPool::ImportContext(const DeviceContext& context,
                                                            SliceObservation observer) const {
  if (!available())
    throw std::runtime_error("DMA context import after revocation");
  auto result = std::unique_ptr<DeviceDmaPool>(
      new DeviceDmaPool(context.device(), state_->facts, &backing(), duplicate(ShareDescriptor()),
                        duplicate(ControlDescriptor()), &context, state_));
  result->state_->observer = std::move(observer);
  result->state_->observer.emit(SliceObservation::Event::ContextImported);
  result->disk_owner_ = disk_owner_;
  result->disk_devices_ = disk_devices_;
  return result;
}

DeviceDmaPool::CaptureReservation::CaptureReservation(std::shared_ptr<State> state) noexcept
    : state_(std::move(state)) {
}

DeviceDmaPool::CaptureReservation::CaptureReservation(CaptureReservation&&) noexcept = default;

DeviceDmaPool::CaptureReservation::~CaptureReservation() noexcept {
  if (state_) {
    AdmissionGuard gate(*state_->control, state_->observer);
    if (gate.held)
      for (unsigned i = 0; i < kDmaSlots; ++i)
        state_->control->placement[i] = i;
    state_->control->capture_callbacks.store(0);
    state_->control->capture_windows.store(0, std::memory_order_release);
    state_->control->WakeProgress();
  }
}

DeviceDmaPool::CaptureReservation DeviceDmaPool::ReserveCapture(std::uint32_t windows,
                                                                std::uint32_t independent,
                                                                unsigned callbacks) {
  if (!windows || windows > kDmaSlots || independent >= windows || callbacks > 2 ||
      callbacks > windows - independent)
    throw std::invalid_argument("invalid capture window count");
  AdmissionGuard gate(*state_->control, state_->observer);
  if (!gate.held || !available() || state_->control->capture_windows.load())
    throw std::runtime_error("DMA capture scheduling unavailable");
  auto& control = *state_->control;
  auto order = control.placement;
  std::array<unsigned, kDmaSlots> carried;
  carried.fill(kRanges);
  if (callbacks) {
    if (available_callbacks() < callbacks)
      throw std::runtime_error("DMA producer callback capacity unavailable");
    const auto latest = control.latest.load(std::memory_order_acquire);
    const auto active = [latest](const Range& range) {
      const auto state = range.state.load(std::memory_order_acquire);
      return state &&
             (state != kPublished || range.publication.load(std::memory_order_acquire) == latest);
    };
    // Only a complete, previously charged source can consume a retained
    // place. Pin its current publication across grant inspection. An editor
    // already writing, a fragment or a preimage remains ordinary occupancy.
    const auto compatible = [&](unsigned index) {
      auto& slot = control.slots[index];
      if (!control.retained[index].load() && !slot.occupied_carry())
        return false;
      const auto found = std::ranges::find_if(slot.ranges, active);
      if (found == slot.ranges.end() || !acquire_reader(*found))
        return false;
      const auto range = static_cast<unsigned>(found - slot.ranges.begin());
      const auto& grant = found->grant;
      const auto& request = grant.request;
      const auto& ticket = grant.ticket;
      const auto active_epoch = control.producer.load();
      const bool captured =
          request.producer_epoch && request.producer_epoch != active_epoch &&
          (request.producer == DmaProducer::Capture || request.producer == DmaProducer::Desktop);
      const bool conversion = found->paired_epoch && found->paired_epoch != active_epoch &&
                              request.producer == DmaProducer::Cuda && !request.producer_epoch;
      const auto& shape = request.view.shape;
      const bool compatible_layout =
          shape.element == SourceElement::U8 && (shape.layout == SourceLayout::Packed ||
                                                 (captured && shape.layout == SourceLayout::Nv12));
      const bool match = (captured || conversion) && compatible_layout && !request.cache &&
                         request.valid() && !grant.offset &&
                         request.padded_bytes == kDmaSlotBytes && ticket.epoch == backing().epoch &&
                         ticket.slot == index && ticket.range == range && ticket.generation &&
                         found->publication.load(std::memory_order_acquire) != latest &&
                         (found->state.load(std::memory_order_acquire) & kReaders) > 1 &&
                         (control.retained[index].load() || slot.occupied_carry(1));
      found->ReleaseReader();
      if (match)
        carried[index] = range;
      return match;
    };
    // Place retained sources first, even if enough free addresses exist.
    // Otherwise an old result would displace an ordinary file or edit root.
    unsigned end = kDmaSlots;
    const auto spare = independent - std::min(independent, 2U);
    for (unsigned i = end; i && kDmaSlots - end < spare; --i)
      if (compatible(order[i - 1]))
        std::swap(order[i - 1], order[--end]);
    for (unsigned i = end; i && end > kDmaSlots - windows; --i)
      if (std::ranges::none_of(control.slots[order[i - 1]].ranges, active))
        std::swap(order[i - 1], order[--end]);
    if (end != kDmaSlots - windows)
      throw std::runtime_error("DMA capture working set blocked by retained source readers");
  }
  if (!available())
    throw std::runtime_error("DMA capture scheduling unavailable");
  control.placement = order;
  for (unsigned i = 0; i < kDmaSlots; ++i)
    control.slots[i].carried = carried[i];
  control.independent_limit = independent;
  control.capture_callbacks.store(callbacks);
  control.capture_windows.store(windows, std::memory_order_release);
  control.WakeProgress();
  return CaptureReservation(state_);
}

DeviceDmaPool::Lease DeviceDmaPool::RetainLocked(const DmaGrant& grant) const noexcept {
  auto& control = *state_->control;
  const auto slot = grant.ticket.slot;
  const auto foreground = std::span(control.placement).last(control.capture_windows.load());
  Lease result{state_, grant, Lease::Kind::Read};
  auto& count = control.retained[slot];
  if (control.independent_limit && std::ranges::contains(foreground, slot)) {
    const auto charged = [&](unsigned i) {
      return control.retained[i].load() != 0 ||
             control.slots[i].occupied_carry(i == slot ? 1U : 0U);
    };
    if (!charged(slot) && std::ranges::count_if(foreground, charged) >= control.independent_limit)
      return {};
  } else if (grant.offset || grant.request.padded_bytes != kDmaSlotBytes ||
             (!count.load() && !control.slots[slot].occupied_carry(1))) {
    return result;
  }
  // An alias taken after withdrawal still follows its full retained range
  // across a later reservation. The reader pin prevents generation reuse.
  count.fetch_add(1);
  result.retained_ = true;
  return result;
}

bool DeviceDmaPool::ReserveCaptureFrame(const DmaRequest& source, Lease& writer,
                                        Lease* conversion) {
  if (writer || conversion == &writer || (conversion && *conversion) || !source.valid() ||
      !source.producer_epoch || source.padded_bytes != kDmaSlotBytes)
    throw std::invalid_argument("invalid capture source reservation");
  const unsigned count = conversion ? 2U : 1U;
  const std::array outputs{&writer, conversion};
  const auto requested = std::span(outputs).first(count);
  EventMask claimed{};
  {
    // A busy editor or file admission is pressure for this frame only. The
    // physical producer must keep draining input even when that owner stalls.
    AdmissionGuard gate(*state_->control, state_->observer, AdmissionGuard::Mode::Try);
    if (!gate.held || !available())
      return false;
    auto bits = state_->available_events.load(std::memory_order_acquire);
    if (std::popcount(bits) < static_cast<int>(count))
      return false;
    writer = ReserveLocked(source, false);
    if (!writer)
      return false;
    if (conversion) {
      // A required second allocation is capacity only until the consumer binds
      // the actual output crop and order. Packed views need no second grant.
      auto capacity = source;
      capacity.producer = DmaProducer::Cuda;
      capacity.producer_epoch = 0;
      capacity.alignment = 4096;
      capacity.key.useful_bytes = kDmaSlotBytes;
      capacity.view = {{SourceLayout::Numeric, SourceChannels::Scalar, SourceElement::U8,
                        kDmaSlotBytes, 1, kDmaSlotBytes},
                       0,
                       kDmaSlotBytes};
      for (const bool evict : {false, true}) {
        for (unsigned i = kDmaSlots; i > background_slots(); --i) {
          if (auto grant =
                  state_->ReserveSlot(state_->control->placement[i - 1], capacity, evict)) {
            if (source.producer == DmaProducer::Capture)
              state_->At(grant->ticket).paired_epoch = source.producer_epoch;
            *conversion = Lease(state_, *grant, Lease::Kind::Write);
            break;
          }
        }
        if (*conversion)
          break;
      }
    }
    if (!conversion || *conversion) {
      for (;;) {
        const auto claim = state_->ClaimEvents(bits, count, 0);
        if (claim) {
          claimed = *claim;
          break;
        }
        if (claim.error() == State::EventRefusal::Pressure)
          break;
      }
    }
    if (!claimed) {
      // No address escaped. Roll back without waking ourselves on a failed offer.
      for (auto* lease : requested)
        if (*lease) {
          state_->At(lease->grant_.ticket).state.store(0, std::memory_order_release);
          lease->state_.reset();
        }
      return false;
    }
  }
  for (auto* lease : requested)
    lease->event_ = state_->TakeEvent(claimed);
  for (auto* lease : requested) {
    state_->observer.emit(SliceObservation::Event::Acquired, &lease->grant_);
  }
  return true;
}

void DeviceDmaPool::Lease::BindDestination(const DmaRequest& request) {
  if (!state_ || submitted_ || kind_ != Kind::Write || event_ == kDeferredCapacity ||
      grant_.request.view.shape.layout != SourceLayout::Numeric ||
      grant_.request.producer != DmaProducer::Cuda || !request.valid() || request.cache ||
      request.producer != DmaProducer::Cuda || request.producer_epoch ||
      request.view.shape.layout != SourceLayout::Packed ||
      request.view.shape.element != SourceElement::U8 ||
      request.padded_bytes != grant_.request.padded_bytes ||
      request.placement_alignment() > grant_.request.placement_alignment() || request.view.offset ||
      request.view.bytes > request.key.useful_bytes)
    throw std::invalid_argument("invalid reserved conversion destination");
  AdmissionGuard gate(*state_->control, state_->observer);
  if (!gate.held || !ready())
    throw std::runtime_error("conversion admission revoked");
  auto& record = state_->At(grant_.ticket);
  if (record.state.load() != kWriting || record.grant.ticket != grant_.ticket)
    throw std::runtime_error("stale conversion reservation");
  grant_.request = record.grant.request = request;
}

DeviceDmaPool::Lease DeviceDmaPool::Reserve(const DmaRequest& request, bool preload) {
  if (!request.valid())
    throw std::invalid_argument("invalid or oversized DMA source range");
  AdmissionGuard gate(*state_->control, state_->observer);
  if (!gate.held) {
    Quarantine();
    return {};
  }
  auto lease = ReserveLocked(request, preload);
  gate.Release();
  if (state_->observer.report && request.producer == DmaProducer::Cuda) {
    if (lease)
      state_->observer.emit(SliceObservation::Event::Acquired, &lease.grant());
    else
      state_->observer.emit(SliceObservation::Event::GroupPressure);
  }
  return lease;
}

DeviceDmaPool::Lease DeviceDmaPool::ReserveLocked(const DmaRequest& request, bool preload) {
  if (!available())
    return {};
  if (backing().kind == SourceBacking::CudaAllocation && request.producer != DmaProducer::Cuda)
    throw std::runtime_error("external producers require the verified DMA-BUF backing");
  const bool live = request.producer == DmaProducer::Capture ||
                    request.producer == DmaProducer::Desktop || request.producer_epoch;
  // Prefer the final window for capture. Background prefetch never consumes it.
  const auto reserved =
      std::max(preload ? 1U : 0U, state_->control->capture_windows.load(std::memory_order_acquire));
  if (reserved > kDmaSlots)
    return {};
  // Transient CUDA outputs prefer a cold grant at the same address.
  const bool scratch = request.producer == DmaProducer::Cuda && !request.cache && !live;
  const auto limit = live ? (state_->control->capture_callbacks.load() ? reserved : kDmaSlots)
                          : kDmaSlots - reserved;
  for (const bool evict : {scratch, true})
    for (std::uint32_t i = 0; i < limit; ++i)
      if (auto grant = state_->ReserveSlot(state_->control->placement[live ? kDmaSlots - 1 - i : i],
                                           request, evict))
        return {state_, *grant, Lease::Kind::Write};
  return {};
}

unsigned DeviceDmaPool::available_callbacks() const noexcept {
  return std::popcount(state_->available_events.load(std::memory_order_relaxed));
}

void DeviceDmaPool::ObserveResidency() const noexcept {
  if (!state_->observer.report)
    return;
  std::array<DmaGrant, kDmaSlots * kRanges> resident;
  std::size_t count{};
  AdmissionGuard gate(*state_->control, state_->observer);
  if (!gate.held)
    return;
  for (auto& slot : state_->control->slots)
    for (auto& range : slot.ranges) {
      if (!acquire_reader(range))
        continue;
      if (range.grant.request.cache || (range.grant.request.producer == DmaProducer::Cuda &&
                                        (range.state.load() & kReaders) > 1U))
        resident[count++] = range.grant;
      range.ReleaseReader();
    }
  gate.Release();
  for (std::size_t i = 0; i < count; ++i)
    state_->observer.emit(SliceObservation::Event::Resident, &resident[i]);
}

void DeviceDmaPool::ObserveConsumer(const DmaGrant& grant) const noexcept {
  state_->observer.emit(SliceObservation::Event::Consumer, &grant);
}

bool DeviceDmaPool::SubmitReaders(std::span<Lease* const> leases, std::span<DmaAccess> output,
                                  std::stop_token stop) {
  if (leases.empty() || leases.size() != output.size() || leases.size() > kDeferredCapacity)
    throw std::invalid_argument("invalid DMA consumer group");
  for (std::size_t i = 0; i < leases.size(); ++i) {
    auto* lease = leases[i];
    if (!lease || lease->state_ != state_ || lease->submitted_ ||
        lease->event_ != kDeferredCapacity || std::ranges::contains(leases.first(i), lease))
      throw std::logic_error("invalid DMA reader");
  }
  // Reserve every callback bit in one transition, including against single
  // issuers. A waiter owns no partial reservation and holds no lock.
  for (;;) {
    const auto observed = progress();
    if (!available())
      throw std::runtime_error("DMA callback reservation revoked");
    if (stop.stop_requested())
      return false;
    AdmissionGuard gate(*state_->control, state_->observer);
    if (!gate.held)
      throw std::runtime_error("DMA callback reservation revoked");
    auto slots = state_->available_events.load(std::memory_order_acquire);
    const auto reserved = state_->control->capture_callbacks.load();
    if (leases.size() + reserved > kDeferredCapacity)
      throw std::length_error("DMA reader group exceeds available non-producer callback capacity");
    auto claim = state_->ClaimEvents(slots, leases.size(), reserved);
    if (!claim) {
      if (claim.error() == State::EventRefusal::Contention)
        continue;
      gate.Release();
      state_->observer.emit(SliceObservation::Event::CallbackPressure, &leases.front()->grant_);
      if (!WaitProgress(observed, stop) && !available())
        throw std::runtime_error("DMA callback reservation revoked");
      continue;
    }
    gate.Release();
    for (auto* lease : leases)
      lease->event_ = state_->TakeEvent(*claim);
    try {
      for (std::size_t i = 0; i < leases.size(); ++i)
        output[i] = leases[i]->TrySubmitDeferred().value();
    } catch (...) {
      for (auto* lease : leases)
        lease->NotSubmitted();
      throw;
    }
    return true;
  }
}

DeviceDmaPool::Lease DeviceDmaPool::Acquire(DmaTicket ticket) const noexcept {
  auto read = AcquireDisplay(ticket);
  if (read && read.grant().clean.generation)
    return {};
  return read;
}

DeviceDmaPool::Lease DeviceDmaPool::AcquireDisplay(DmaTicket ticket) const noexcept {
  AdmissionGuard gate(*state_->control, state_->observer);
  if (!state_->ReaderAdmitted(gate))
    return {};
  if (!available() || !valid_ticket(ticket, backing().epoch))
    return {};
  auto& record = state_->At(ticket);
  if (!acquire_reader(record))
    return {};
  if (record.grant.ticket == ticket && available())
    return RetainLocked(record.grant);
  record.ReleaseReader();
  return {};
}

std::uint64_t DeviceDmaPool::BeginProducer() {
  std::uint64_t idle{};
  const auto epoch = state_->Next();
  if (!available() || !state_->control->producer.compare_exchange_strong(idle, epoch))
    throw std::runtime_error("DMA latest producer unavailable");
  return epoch;
}

bool DeviceDmaPool::WithdrawProducer(std::uint64_t epoch) noexcept {
  auto& control = *state_->control;
  constexpr auto closing = std::numeric_limits<std::uint64_t>::max();
  if (!epoch || epoch == closing || !control.producer.compare_exchange_strong(epoch, closing))
    return false;
  // A monotonic empty selection prevents a delayed completion from winning
  // even when its publication CAS raced withdrawal.
  control.latest.store(publication(state_->Next(), hidden_location), std::memory_order_release);
  control.producer.store(0, std::memory_order_release);
  control.WakeProgress();
  return true;
}

DeviceDmaPool::Lease DeviceDmaPool::Latest() const noexcept {
  AdmissionGuard gate(*state_->control, state_->observer);
  if (!state_->ReaderAdmitted(gate))
    return {};
  while (available()) {
    const auto selected = state_->control->latest.load(std::memory_order_acquire);
    if (!selected)
      break;
    const auto range = publication_location(selected);
    if (range >= kDmaSlots * kRanges)
      break;
    auto& record = state_->control->slots[range / kRanges].ranges[range % kRanges];
    if (!acquire_reader(record)) {
      if (selected == state_->control->latest.load(std::memory_order_acquire))
        break;
      continue;
    }
    if (selected == record.publication.load(std::memory_order_relaxed) &&
        selected == state_->control->latest.load(std::memory_order_acquire) && available())
      return RetainLocked(record.grant);
    const auto clean = record.grant.clean;
    const auto provenance = record.grant.provenance;
    const auto publication = record.publication.load(std::memory_order_relaxed);
    if (publication == hidden_publication(selected) && valid_ticket(clean, backing().epoch)) {
      auto& snapshot = state_->At(clean);
      if (acquire_reader(snapshot)) {
        if (snapshot.grant.ticket == clean && snapshot.grant.provenance == provenance &&
            !snapshot.grant.clean.generation &&
            selected == state_->control->latest.load(std::memory_order_acquire) && available()) {
          record.ReleaseReader();
          return {state_, snapshot.grant, Lease::Kind::Read};
        }
        snapshot.ReleaseReader();
      }
    }
    record.ReleaseReader();
    if (selected == state_->control->latest.load(std::memory_order_acquire))
      break;
  }
  return {};
}

DeviceDmaPool::Lease DeviceDmaPool::Cached(const DmaRequest& request) const noexcept {
  AdmissionGuard gate(*state_->control, state_->observer);
  if (!state_->ReaderAdmitted(gate))
    return {};
  return CachedLocked(request);
}

DeviceDmaPool::Lease DeviceDmaPool::CachedLocked(const DmaRequest& request) const noexcept {
  if (!available() || !request.cache || !request.valid())
    return {};
  for (auto index : std::span(state_->control->placement).first(background_slots()))
    for (auto& record : state_->control->slots[index].ranges) {
      if (!acquire_reader(record))
        continue;
      if (record.grant.request == request && !record.grant.revision && available())
        return {state_, record.grant, Lease::Kind::Read};
      record.ReleaseReader();
    }
  return {};
}

DeviceDmaPool::Admission DeviceDmaPool::AcquireGroup(std::span<const DmaRequest> requests,
                                                     std::span<Lease> output) {
  const unsigned count = static_cast<unsigned>(requests.size());
  std::array<bool, kDmaSlots> writers{};
  if (count > kDmaSlots)
    throw std::invalid_argument("oversized source group");
  return AcquireGroup(requests, output, {&count, 1}, std::span(writers).first(count));
}

unsigned DeviceDmaPool::background_slots() const noexcept {
  return kDmaSlots - state_->control->capture_windows.load(std::memory_order_acquire);
}

DeviceDmaPool::Admission DeviceDmaPool::AcquireGroup(std::span<const DmaRequest> requests,
                                                     std::span<Lease> output,
                                                     std::span<const unsigned> lengths,
                                                     std::span<bool> writers) {
  unsigned total{};
  for (auto length : lengths) {
    if (!length || length > kDmaSlots - total)
      throw std::invalid_argument("invalid DMA extent");
    total += length;
  }
  if (total != requests.size() || writers.size() != requests.size() || requests.empty() ||
      requests.size() > kDmaSlots || requests.size() != output.size() ||
      std::ranges::any_of(output, [](const Lease& lease) { return bool(lease); }) ||
      std::ranges::any_of(requests, [](const DmaRequest& request) { return !request.valid(); }))
    throw std::invalid_argument("invalid grouped source grants");
  AdmissionGuard gate(*state_->control, state_->observer);
  if (!gate.held) {
    Quarantine();
    return Admission::Pressure;
  }
  const auto rollback = [&](std::size_t i) {
    auto& lease = output[i];
    if (!lease)
      return;
    auto& range = state_->At(lease.grant_.ticket);
    if (writers[i])
      range.state.store(0, std::memory_order_release);
    else
      range.ReleaseReader();
    lease.state_.reset();
    lease.grant_ = {};
  };
  unsigned first{};
  for (auto length : lengths) {
    unsigned hit{};
    while (hit < length) {
      const auto i = first + hit;
      writers[i] = false;
      output[i] = CachedLocked(requests[i]);
      if (!output[i])
        break;
      ++hit;
    }
    if (hit != length) {
      while (hit)
        rollback(first + --hit);
      std::fill_n(writers.begin() + first, length, true);
    }
    first += length;
  }
  if (backing().kind == SourceBacking::CudaAllocation &&
      std::ranges::any_of(requests,
                          [](const auto& r) { return r.producer != DmaProducer::Cuda; })) {
    for (unsigned i = 0; i < total; ++i)
      rollback(i);
    throw std::runtime_error("external producers require the verified DMA-BUF backing");
  }
  const auto slots = background_slots();
  std::array<unsigned, kDmaSlots> slot{}, offset{}, extent{};
  unsigned replaceable{};
  first = 0;
  for (const auto length : lengths) {
    const auto bit = 1U << first;
    bool unheld = !writers[first];
    for (unsigned i = first; i < first + length; ++i) {
      extent[i] = bit;
      if (unheld && state_->At(output[i].grant_.ticket).state.load(std::memory_order_acquire) !=
                        kPublished + 1)
        unheld = false;
    }
    if (unheld)
      replaceable |= bit;
    first += length;
  }
  // Try to keep every cache entry first. Only a complete, solely trial-held
  // extent may be relocated. Readers arriving via Acquire obey this same gate.
  /// Selects how much existing occupancy a group placement trial must respect.
  enum class Layout {
    /// Tries the request while retaining every currently occupied range.
    Preserve,
    /// Allows eviction of idle ranges and replacement of selected trial-only cache hits.
    Compact,
    /// Tests whether the full request could fit with all ordinary slots empty.
    Empty
  };
  const auto plan = [&](Layout mode, unsigned replace) {
    std::array<SlotLayout, kDmaSlots> layout;
    if (mode != Layout::Empty)
      for (unsigned s = 0; s < slots; ++s) {
        auto& placed = layout[s];
        for (auto& record : state_->control->slots[state_->control->placement[s]].ranges) {
          const auto value = record.state.load(std::memory_order_acquire);
          if (!value)
            continue;
          if (mode == Layout::Compact) {
            if (value == kPublished && record.publication.load(std::memory_order_acquire) !=
                                           state_->control->latest.load(std::memory_order_acquire))
              continue;
            if (value == kPublished + 1 && replace) {
              bool removable = false;
              for (unsigned i = 0; i < total; ++i)
                if ((extent[i] & replace) && &state_->At(output[i].grant_.ticket) == &record) {
                  removable = true;
                  break;
                }
              if (removable)
                continue;
            }
          }
          placed.ranges[placed.used++] = SlotLayout::Span::occupied(record.grant);
        }
      }
    for (unsigned i = 0; i < total; ++i) {
      if (mode != Layout::Empty && !writers[i] && !(extent[i] & replace))
        continue;
      unsigned s = 0;
      while (s < slots && !layout[s].place(requests[i], offset[i]))
        ++s;
      if (s == slots)
        return false;
      slot[i] = s;
    }
    return true;
  };
  unsigned replace{};
  bool complete = plan(Layout::Preserve, 0) || plan(Layout::Compact, 0);
  for (int count = 1; !complete && count <= std::popcount(replaceable); ++count) {
    for (auto mask = replaceable; mask; mask = (mask - 1) & replaceable) {
      if (std::popcount(mask) != count || !plan(Layout::Compact, mask))
        continue;
      replace = mask;
      complete = true;
      break;
    }
  }
  if (!complete) {
    for (unsigned i = 0; i < total; ++i)
      rollback(i);
    if (!plan(Layout::Empty, 0))
      return Admission::Impossible;
    gate.Release();
    state_->observer.emit(SliceObservation::Event::GroupPressure);
    return Admission::Pressure;
  }
  for (unsigned i = 0; i < total; ++i)
    if (extent[i] & replace) {
      rollback(i);
      writers[i] = true;
    }
  for (unsigned i = 0; i < total; ++i)
    if (writers[i]) {
      const auto grant =
          state_->ReserveSlot(state_->control->placement[slot[i]], requests[i], true, offset[i]);
      if (!grant) {
        complete = false;
        break;
      }
      output[i] = Lease(state_, *grant, Lease::Kind::Write);
    }
  if (complete) {
    gate.Release();
    if (state_->observer.report)
      for (const auto& lease : output)
        state_->observer.emit(SliceObservation::Event::Acquired, &lease.grant());
    return std::ranges::contains(writers, true) ? Admission::Write : Admission::Cached;
  }
  for (unsigned i = 0; i < total; ++i)
    rollback(i);
  gate.Release();
  state_->observer.emit(SliceObservation::Event::GroupPressure);
  return Admission::Pressure;
}

DeviceDmaPool::Lease DeviceDmaPool::BeginEdit(DmaTicket ticket) {
  auto check = Acquire(ticket);
  if (!check)
    return {};
  auto& record = state_->At(ticket);
  auto previous = record.state.load(std::memory_order_acquire);
  while ((previous & ~kReaders) == kPublished)
    if (record.state.compare_exchange_weak(previous, previous | kWriting,
                                           std::memory_order_acq_rel)) {
      Lease editor{state_, check.grant(), Lease::Kind::Edit};
      editor.retained_ = std::exchange(check.retained_, false);
      return editor;
    }
  return {};
}

bool DeviceDmaPool::Lease::TryEdit() {
  if (submitted_ || kind_ != Kind::Read || !ready() || registration_ || !state_->Current())
    return false;
  auto& record = state_->At(grant_.ticket);
  auto sole = kPublished | 1U;
  if (!record.state.compare_exchange_strong(sole, kClosed, std::memory_order_acq_rel))
    return false;
  kind_ = Kind::Edit;
  return true;
}

std::uint32_t DeviceDmaPool::Lease::observed_readers() const noexcept {
  return state_ && state_->Available()
             ? state_->At(grant_.ticket).state.load(std::memory_order_relaxed) & kReaders
             : 0U;
}

void DeviceDmaPool::Lease::RestoreEdit(DmaCompletion completion) {
  if (!ready() || kind_ != Kind::Edit || !completion.settled() || !completion.visible ||
      !completion.valid_payload)
    throw std::logic_error("source edit restoration lacks physical completion");
  auto& record = state_->At(grant_.ticket);
  kind_ = Kind::Read;
  submitted_ = false;
  deferred_ = false;
  if (event_ != kDeferredCapacity)
    state_->ReturnEvent(std::exchange(event_, kDeferredCapacity));
  record.state.store(kPublished | 1U, std::memory_order_release);
  state_->control->WakeProgress();
}

DeviceDmaPool::Lease::Lease(std::shared_ptr<State> state, DmaGrant grant, Kind kind) noexcept
    : state_(std::move(state)), grant_(grant), kind_(kind) {
}

DeviceDmaPool::Lease::Lease(Lease&& other) noexcept {
  *this = std::move(other);
}

DeviceDmaPool::Lease& DeviceDmaPool::Lease::operator=(Lease&& other) noexcept {
  if (this != &other) {
    Reset();
    state_ = std::move(other.state_);
    registration_ = std::move(other.registration_);
    grant_ = other.grant_;
    kind_ = other.kind_;
    retained_ = std::exchange(other.retained_, false);
    deferred_ = std::exchange(other.deferred_, false);
    event_ = std::exchange(other.event_, kDeferredCapacity);
    submitted_ = std::exchange(other.submitted_, false);
  }
  return *this;
}

DeviceDmaPool::Lease::~Lease() noexcept {
  Reset();
}

std::shared_ptr<DeviceDmaPool::State> DeviceDmaPool::Lease::Settle(const DmaCompletion* completion,
                                                                   DmaGrant* published) noexcept {
  auto state = std::move(state_);
  if (!published && std::exchange(retained_, false))
    state->control->retained[grant_.ticket.slot].fetch_sub(1);
  state->Finish(grant_.ticket, kind_, completion, published);
  if (submitted_ && !state->Available() && registration_ && event_ != kDeferredCapacity)
    state->retirement->pending[event_].registration = std::move(registration_);
  registration_.reset();
  if (event_ != kDeferredCapacity && state->Available())
    state->ReturnEvent(std::exchange(event_, kDeferredCapacity));
  return state;
}

void DeviceDmaPool::Lease::Reset() noexcept {
  if (!state_)
    return;
  if (submitted_)
    Quarantine();
  else
    Settle(nullptr);
}

void DeviceDmaPool::Lease::RetainRegistration(std::shared_ptr<const void> registration) {
  if (!state_ || submitted_ || kind_ != Kind::Read || registration_ || !registration)
    throw std::logic_error("DMA registration requires an unsubmitted read grant");
  registration_ = std::move(registration);
}

bool DeviceDmaPool::Lease::ready() const noexcept {
  if (!state_ || !state_->Available())
    return false;
  return kind_ != Kind::Edit ||
         state_->At(grant_.ticket).state.load(std::memory_order_acquire) == kClosed;
}

bool DeviceDmaPool::Lease::WaitReady(std::stop_token stop) const {
  if (!state_ || kind_ != Kind::Edit)
    return !stop.stop_requested() && ready();
  auto& range = state_->At(grant_.ticket);
  std::stop_callback wake(stop, [&range] { range.WakeEditor(); });
  for (;;) {
    const auto observed = std::atomic_ref(range.changed).load(std::memory_order_acquire);
    if (stop.stop_requested() || !state_->Available())
      return false;
    if (ready())
      return true;
    if (::syscall(SYS_futex, &range.changed, FUTEX_WAIT, observed, nullptr) < 0 && errno != EINTR &&
        errno != EAGAIN)
      throw std::system_error(errno, std::generic_category(), "wait for DMA readers");
  }
}

std::optional<DmaAccess> DeviceDmaPool::Lease::BeginSubmission(bool deferred) {
  if (submitted_ || !ready())
    throw std::runtime_error("DMA grant unavailable or already submitted");
  const auto& request = grant_.request;
  const auto alignment = request.placement_alignment();
  const auto address =
      state_->buffer.Address(grant_.ticket.slot, grant_.offset, request.padded_bytes, alignment);
  const bool mapped = address && (address + request.view.offset) % alignment == 0;
  // Reserve bounded terminal custody for every external registration before
  // exposing the address, including a synchronous caller that may abandon it.
  deferred_ = deferred;
  if ((deferred || registration_) && mapped && event_ == kDeferredCapacity)
    event_ = state_->ReserveEvent(
        kind_ == Kind::Write && request.producer == DmaProducer::Desktop && request.producer_epoch);
  // A returned bit can race revocation. Check the live receipt after the
  // reservation attempt, even when the local queue was full.
  if (!mapped || !state_->Current())
    throw std::runtime_error("DMA grant exceeds its mapping or has been revoked");
  if ((deferred || registration_) && event_ == kDeferredCapacity) {
    state_->observer.emit(SliceObservation::Event::CallbackPressure, &grant_);
    return {};
  }
  submitted_ = true;
  if (kind_ == Kind::Read || deferred)
    state_->observer.emit(SliceObservation::Event::Submitted, &grant_);
  return DmaAccess{address,
                   state_->buffer.backing().kind == SourceBacking::ExporterDmaBuf
                       ? state_->buffer.descriptor()
                       : -1,
                   grant_};
}

DmaAccess DeviceDmaPool::Lease::Submit() {
  auto access = BeginSubmission(false);
  if (!access)
    throw std::runtime_error("DMA registration custody exhausted");
  return *access;
}

std::optional<DmaAccess> DeviceDmaPool::Lease::TrySubmitDeferred() {
  return BeginSubmission(true);
}

void DeviceDmaPool::Lease::WriteGdr(std::uint32_t offset, std::span<const std::byte> bytes) {
  if (!submitted_ || !state_ || kind_ != Kind::Write ||
      grant_.request.producer != DmaProducer::Cuda || bytes.size() > kDmaSlotBytes ||
      !grant_.contains(offset, static_cast<std::uint32_t>(bytes.size())) || !state_->Current())
    throw std::runtime_error("GDRCopy write outside an exclusive source grant");
  std::chrono::nanoseconds wait;
  state_->buffer.WriteGdr(grant_.arena_offset() + offset, bytes,
                          state_->observer.report ? &wait : nullptr);
  if (state_->observer.report)
    state_->observer.emit(SliceObservation::Event::GdrWait, &grant_, wait);
}

void DeviceDmaPool::Lease::NotSubmitted() noexcept {
  submitted_ = false;
  Reset();
}

void DeviceDmaPool::Lease::Complete(DmaCompletion completion) {
  if (!submitted_ || !state_)
    throw std::logic_error("DMA completion without original submission");
  auto state = Settle(&completion);
  if (!state->Available())
    throw std::runtime_error("uncertain DMA completion, backing quarantined");
}

DeviceDmaPool::Lease DeviceDmaPool::Lease::PublishAndRead(DmaCompletion completion) {
  if (!submitted_ || !state_ || kind_ == Kind::Read || !completion.valid_payload ||
      completion.cancellation_requested)
    throw std::logic_error("DMA publication requires a completed writer");
  DmaGrant published;
  auto state = Settle(&completion, &published);
  if (!state->Available())
    throw std::runtime_error("DMA publication failed, backing quarantined");
  Lease read{std::move(state), published, Kind::Read};
  read.retained_ = std::exchange(retained_, false);
  return read;
}

void DeviceDmaPool::Lease::CompleteAfter(CUstream stream, DmaCompletion completion) {
  if (!submitted_ || !state_)
    throw std::logic_error("DMA stream completion without original submission");
  if (!deferred_ || event_ == kDeferredCapacity || !completion.settled()) {
    Quarantine();
    throw std::logic_error(
        "DMA stream retirement requires a reserved callback and settled producer work");
  }
  auto state = std::move(state_);
  state->Queue(std::exchange(event_, kDeferredCapacity), grant_.ticket, kind_,
               std::exchange(retained_, false), completion, stream, std::move(registration_));
}

void DeviceDmaPool::Lease::Quarantine(cudaError_t failure) noexcept {
  if (state_) {
    state_->Fail(failure);
    if (registration_ && event_ != kDeferredCapacity)
      state_->retirement->pending[event_].registration = std::move(registration_);
  }
  state_.reset();
}
}  // namespace mmltk::frameworks::gpu
