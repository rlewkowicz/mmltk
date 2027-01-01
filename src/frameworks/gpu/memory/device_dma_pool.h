#pragma once
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <memory_resource>
#include <utility>
#include <optional>
#include <span>
#include <stop_token>
#include <cuda.h>
#include <cuda_runtime_api.h>
#include "common/io/scoped_fd.h"
#include "frameworks/gpu/image/image_geometry.h"
#include "dma_backing.h"

namespace mmltk::frameworks::gpu {
class DeviceContext;
struct DmaCapability;

/// Identifies a source payload at a particular object generation and byte extent.
struct DmaSourceKey final {
  /// Identifies the originating object or shard and must be nonzero for cacheable requests.
  std::array<std::uint8_t, 16> object{};
  /// Nonzero source version used to reject stale cached data.
  std::uint64_t generation{};
  /// Identifies the logical sample associated with the payload.
  std::uint64_t sample{};
  /// Starting byte offset in the source object, aligned for storage reads.
  std::uint64_t extent{};
  /// Distinguishes dataset partitions sharing source storage.
  std::uint32_t split{};
  /// Number of meaningful bytes required before any trailing transfer padding.
  std::uint32_t useful_bytes{};
  /// Checksum of the source manifest defining the cached object.
  std::array<std::uint8_t, 32> manifest{};
  /// Expected payload digest for verifying the source extent.
  std::array<std::uint8_t, 32> digest{};
  /// Requires exact agreement on source identity, geometry and both checksums.
  bool operator==(const DmaSourceKey&) const = default;
};
/// Specifies which producer will initialize a reserved range.
enum class DmaProducer : std::uint8_t {
  /// Reads aligned data from a filesystem object.
  File,
  /// Transfers an aligned extent from an authorized raw storage region.
  RawRegion,
  /// Receives an uncached frame from a live capture device.
  Capture,
  /// Receives uncached desktop pixels for presentation or analysis.
  Desktop,
  /// Uses a device-side producer or a CUDA-owned transfer destination.
  Cuda
};

/// Describes one aligned source allocation and the view to be published within it.
struct DmaRequest final {
  /// Binds the requested byte range to its source and useful size.
  DmaSourceKey key{};
  /// Specifies element layout, geometry and byte coverage within the reservation.
  SourceImageView view{};
  /// Full transfer and reservation length in bytes, bounded by one slot.
  std::uint32_t padded_bytes{};
  /// Power-of-two byte boundary dividing slot and padded sizes, defaulting to 4096.
  std::uint32_t alignment = 4096;
  /// Selects producer-specific validation and placement rules.
  DmaProducer producer{};
  /// Requests reusable residency for an identified source without a live producer epoch.
  bool cache{};
  /// Associates an eligible write with the active latest-frame producer, zero for independent work.
  std::uint64_t producer_epoch{};
  /// Returns the greater of requested byte alignment and element size.
  [[nodiscard]] std::uint32_t placement_alignment() const noexcept;
  /// Checks bounded geometry, useful bytes, alignment, generation and producer-specific cache
  /// rules.
  [[nodiscard]] bool valid() const noexcept;
  /// Compares the entire allocation request for exact cache reuse.
  bool operator==(const DmaRequest&) const = default;
};

/// Names one assigned range generation within an arena incarnation.
struct DmaTicket final {
  /// Matches the physical backing to prevent reuse across pool replacements.
  std::uint64_t epoch{};
  /// Changes on reassignment or publication of an edit.
  std::uint64_t generation{};
  /// Zero-based physical slot index independent of scheduling order.
  std::uint32_t slot{};
  /// Zero-based range record within the selected slot.
  std::uint32_t range{};
  /// Requires matching arena, generation and physical coordinates.
  bool operator==(const DmaTicket&) const = default;
};

/// Describes an assigned byte interval with its publication identity and established coverage.
struct DmaGrant final {
  /// Identifies the precise allocation generation required to reacquire this grant.
  DmaTicket ticket{};
  /// Preserves the source and layout constraints governing the allocation.
  DmaRequest request{};
  /// Byte displacement from the start of the physical slot.
  std::uint32_t offset{};
  /// Counts edits published against this allocation.
  std::uint64_t revision{};
  /// Links related edit and snapshot grants to their source generation.
  DmaTicket provenance{};
  /// Names the clean snapshot associated with presentation-only pixels.
  DmaTicket clean{};
  /// Contiguous initialized bytes starting at the root view offset, including attested padding.
  std::uint32_t
      initialized_bytes{};  // Contiguous from the root view offset, including attested padding.

  /// Returns the absolute byte offset from the beginning of the source arena.
  [[nodiscard]] constexpr std::uint32_t arena_offset() const noexcept {
    return ticket.slot * kDmaSlotBytes + offset;
  }

  /// Checks a nonempty grant-relative byte interval against the full padded allocation.
  [[nodiscard]] constexpr bool contains(std::uint32_t relative,
                                        std::uint32_t bytes) const noexcept {
    return bytes && relative < request.padded_bytes && bytes <= request.padded_bytes - relative;
  }
};

// CUDA accesses, including explicit H2D, use this context-local mapping.
// The borrowed DMA-BUF is for separately qualified registrations. None of
// these facts establishes GDRCopy pinning or CPU visibility of imported VRAM.
/// Returns submission-scoped device access and any descriptor eligible for independent
/// registration.
struct DmaAccess final {
  /// Context-local CUDA address at the start of the grant.
  CUdeviceptr address{};
  /// Borrowed exporter descriptor, negative for CUDA-only backing.
  int dma_buf = -1;
  /// Captures the ticket and bounds that limit every submitted access.
  DmaGrant grant{};
};

/// Records independent physical completion, cancellation, visibility and payload publication facts.
struct DmaCompletion final {
  /// Confirms the original physical operation has finished.
  bool original{};
  /// Indicates that settlement also requires cancellation drainage.
  bool cancellation_requested{};
  /// Confirms that outstanding cancellation work has finished.
  bool cancellation_drained{};
  /// Attests that the destination can observe the completed writes.
  bool visible{};
  /// Permits publication of completed producer output when all other conditions hold.
  bool valid_payload{};
  /// Hides an edited frame from clean discovery and requires snapshot and provenance tickets.
  bool presentation_only{};
  /// Identifies the common source of an edit and its clean snapshot.
  DmaTicket provenance{};
  /// Provides the original pixels for clean readers during presentation.
  DmaTicket clean{};
  /// Attests contiguous initialized bytes from the root view offset, defaulting to dense coverage
  /// when zero.
  std::uint32_t
      initialized_bytes{};  // Contiguous from the root view offset, including attested padding.

  /// Requires original completion and drainage of any requested cancellation.
  [[nodiscard]] constexpr bool settled() const noexcept {
    return original && (!cancellation_requested || cancellation_drained);
  }
};

/// Receive synchronous measurements, including under admission locks and on CUDA callback threads.
/// Keep reporters nonblocking and avoid CUDA or pool reentry.
struct SliceObservation final {
  /// Classifies admission, transfer, publication and retirement measurements.
  enum class Event : std::uint8_t {
    /// Reports elapsed time spent acquiring the admission gate.
    AdmissionWait,
    /// Reports an allocation attempt blocked by current range occupancy.
    GroupPressure,
    /// Reports inability to reserve the required deferred callback records.
    CallbackPressure,
    /// Identifies a grant acquired by a successful reservation.
    Acquired,
    /// Marks a submission exposing access to a consumer or deferred operation.
    Submitted,
    /// Reports a valid grant reaching publication.
    Published,
    /// Identifies a cached or actively retained CUDA allocation in a residency snapshot.
    Resident,
    /// Reports a cached range removed to make room for another grant.
    Evicted,
    /// Marks a caller-reported use of the observed grant.
    Consumer,
    /// Reports a completed read or discarded producer submission.
    Retired,
    /// Measures time spent acquiring the mapped host write lock.
    GdrWait,
    /// Signals that this call installed the fixed GDR registration.
    GdrPinned,
    /// Signals successful import of the shared arena into another CUDA context.
    ContextImported,
    /// Measures time spent inside the admission gate.
    AdmissionHold,
    /// Measures time spent reporting admission timing after gate release.
    ObserverDelay
  };
  /// Monotonic clock used to measure pool contention and callback overhead.
  using Clock = std::chrono::steady_clock;
  /// Retains observer data for the lifetime of installed reporting callbacks.
  std::shared_ptr<void> context{};
  /// Receives a borrowed optional grant and nanosecond duration without throwing.
  void (*report)(void*, Event, const DmaGrant*, std::chrono::nanoseconds) noexcept {};

  /// Dispatches an observation when a reporter exists and otherwise does nothing.
  void emit(Event event, const DmaGrant* grant = nullptr,
            std::chrono::nanoseconds elapsed = {}) const noexcept {
    if (report)
      report(context.get(), event, grant, elapsed);
  }
};

// Query while the consuming context is current. Original device completion
// is a separate prerequisite for every visibility operation.
/// Determines whether importing external writes requires an explicit CUDA visibility flush.
class DmaVisibility final {
public:
  /// Queries the consuming device and rejects ordering that lacks a supported host flush.
  explicit DmaVisibility(int device);
  /// After original completion, flushes external writes to the current owner context when
  /// necessary.
  void AfterCompletion() const;

private:
  /// Records whether native device ordering requires a host-initiated visibility operation.
  bool flush_{};
};
class DeviceDmaSession;
class DeviceDmaChild;

/// Arbitrates fixed GPU source ranges and physical retirement across shared processes and
/// context-local mappings.
class DeviceDmaPool final {
  struct State;
  /// Represents available or claimed context-local retirement callbacks as individual bits.
  using EventMask = std::uint64_t;

public:
  // One callback record per bit, local to this CUDA context.
  /// Maximum number of simultaneous deferred retirements supported by one CUDA context.
  static constexpr std::uint8_t kDeferredCapacity = std::numeric_limits<EventMask>::digits;

  /// Reserves capture windows and optional callback capacity until its lifetime ends.
  class CaptureReservation final {
  public:
    /// Prevents duplicate release of protected capture capacity.
    CaptureReservation(const CaptureReservation&) = delete;
    /// Disallows copying another producer's reservation into a live one.
    CaptureReservation& operator=(const CaptureReservation&) = delete;
    /// Transfers the reservation without reopening background admission.
    CaptureReservation(CaptureReservation&&) noexcept;
    /// Restores ordinary placement, returns callback headroom and wakes capacity waiters.
    ~CaptureReservation() noexcept;

  private:
    friend class DeviceDmaPool;
    /// Retains pool state after the capture reservation has been installed.
    explicit CaptureReservation(std::shared_ptr<State> state) noexcept;
    /// Keeps shared scheduling control alive until reserved windows are returned.
    std::shared_ptr<State> state_;
  };
  class PeerWriter;

  /// Holds a single read, write or edit grant through explicit physical retirement.
  class Lease final {
  public:
    /// Starts empty and ready to receive a reserved or acquired grant.
    Lease() noexcept = default;
    /// Returns unsubmitted access and quarantines submitted work left without settlement.
    ~Lease() noexcept;
    /// Forbids duplicating a physical grant and its completion obligation.
    Lease(const Lease&) = delete;
    /// Disallows sharing a ticket's responsibility for release by assignment.
    Lease& operator=(const Lease&) = delete;
    /// Transfers the grant, retained registration and pending retirement obligations.
    Lease(Lease&&) noexcept;
    /// Resolves current ownership before adopting another lease's submission state.
    Lease& operator=(Lease&&) noexcept;

    /// Indicates whether this lease still holds pool state.
    [[nodiscard]] explicit operator bool() const noexcept { return static_cast<bool>(state_); }

    /// Reports whether the lease counts toward retained capture capacity.
    [[nodiscard]] bool independently_charged() const noexcept { return state_ && retained_; }

    /// Samples the current reader count for diagnostics without guaranteeing exclusive promotion.
    [[nodiscard]] std::uint32_t observed_readers() const noexcept;

    /// Borrows the captured grant metadata, which alone confers no access.
    [[nodiscard]] const DmaGrant& grant() const noexcept { return grant_; }

    // Keep a producer's host registration through physical reader retirement.
    // Destruction must not call CUDA. Releases on an issuer or at pool shutdown.
    // An unsubmitted allocation may narrow its original checked range once.
    /// Binds an unsubmitted conversion reservation once to a compatible packed eight-bit
    /// destination.
    void BindDestination(const DmaRequest&);
    /// Pins one host registration before read submission for release outside the CUDA callback.
    void RetainRegistration(std::shared_ptr<const void>);
    /// Checks current availability and, for an editor, completion of prior readers.
    [[nodiscard]] bool ready() const noexcept;
    /// Waits for prior readers of an edit and returns false on cancellation or unavailable storage.
    [[nodiscard]] bool WaitReady(std::stop_token stop = {}) const;
    /// Exposes checked grant access and requires explicit physical completion or publication.
    [[nodiscard]] DmaAccess Submit();
    /// Atomically promotes a sole eligible reader to editor, preserving the read on refusal.
    [[nodiscard]] bool TryEdit();
    /// Reopens a settled, visible restoration as one read of the same generation.
    void RestoreEdit(DmaCompletion);
    /// Reserves stream retirement before exposing access, returning empty on retryable callback
    /// pressure.
    [[nodiscard]] std::optional<DmaAccess> TrySubmitDeferred();
    // Only when no physical work was issued.
    /// Copies host bytes within a submitted CUDA writer using a grant-relative byte offset.
    void WriteGdr(std::uint32_t offset, std::span<const std::byte>);
    /// Abandon a lease only if the caller can guarantee no physical operation was issued.
    void NotSubmitted() noexcept;
    /// Settles a submitted grant and throws if completion uncertainty quarantined the backing.
    void Complete(DmaCompletion completion);
    /// Publishes valid uncancelled output and returns an uninterrupted read of the resulting
    /// generation.
    [[nodiscard]] Lease PublishAndRead(DmaCompletion completion);
    /// Queue deferred retirement on a nonnull stream in the owning context. Missing callback
    /// credit, unsettled producer work or an invalid stream quarantines the pool.
    void CompleteAfter(CUstream stream, DmaCompletion completion);
    /// Revokes the backing and retains unresolved registration resources before abandoning the
    /// lease.
    void Quarantine(cudaError_t failure = cudaErrorUnknown) noexcept;

  private:
    friend class DeviceDmaPool;
    friend struct State;
    friend class PeerWriter;
    /// Determines how this grant enters submission and retires.
    enum class Kind : std::uint8_t {
      /// Pins an existing publication against eviction or overwrite.
      Read,
      /// Exclusively initializes a newly assigned range.
      Write,
      /// Closes an existing publication to new readers before modifying it.
      Edit
    };
    /// Adopts a grant whose physical access was established by pool admission.
    Lease(std::shared_ptr<State> state, DmaGrant grant, Kind kind) noexcept;
    /// Validates mapping and revocation after reserving any callback or registration custody
    /// needed.
    [[nodiscard]] std::optional<DmaAccess> BeginSubmission(bool deferred);
    /// Finishes the range and reconciles registration, callback and independent retention charges.
    std::shared_ptr<State> Settle(const DmaCompletion* completion,
                                  DmaGrant* published = nullptr) noexcept;
    /// Returns unused access or quarantines an unresolved submission.
    void Reset() noexcept;
    /// Pins the local mapping and shared control for the grant lifetime.
    std::shared_ptr<State> state_;
    /// Holds a producer registration until the final physical read has settled.
    std::shared_ptr<const void> registration_;
    /// Stores the granted ticket and request used for submission and release.
    DmaGrant grant_{};
    /// Selects the retirement rules for this range access.
    Kind kind_{};
    /// Tracks an independent capture charge that must follow the reader or editor.
    bool retained_{};
    /// Records whether submission reserved a stream callback for final retirement.
    bool deferred_{};
    /// Reserved callback index or the capacity sentinel when no record is held.
    std::uint8_t event_ = kDeferredCapacity;
    /// Marks that a physical address escaped and requires explicit resolution.
    bool submitted_{};
  };

  // One persistent foreign write-only mapping. Begin checks a currently
  // submitted producer or editor lease. Its owner keeps that exact lease
  // through the stream handoff and Acknowledge on the receiver.
  /// Reuses a write-only mapping between two GPUs for one acknowledged publication at a time.
  class PeerWriter final {
  public:
    /// Requires distinct verified exporters and the current destination context, then qualifies and
    /// imports the mapping.
    PeerWriter(DeviceDmaPool& source, DeviceDmaPool& destination);
    /// Attempts closure and quarantines both endpoints if a publication remains unresolved.
    ~PeerWriter() noexcept;
    /// Prevents multiple senders from owning the same publication turn.
    PeerWriter(const PeerWriter&) = delete;
    /// Disallows copying an outstanding handoff or its foreign mapping.
    PeerWriter& operator=(const PeerWriter&) = delete;
    /// Validates a submitted exclusive receiver range, clears its marker and returns the remote
    /// write address.
    [[nodiscard]] CUdeviceptr Begin(const Lease&, CUdeviceptr local, std::uint32_t bytes,
                                    CUstream destination);
    /// Enqueue a rectangle with common byte offset, pitch and row width, bounded by source
    /// initialization and destination capacity.
    void WriteRows(const Lease& source, std::uint32_t offset, std::uint32_t pitch,
                   std::uint32_t row_bytes, std::uint32_t rows, CUstream);
    /// Enqueues the generation marker and records sender completion after the payload writes.
    void Publish(CUstream source);
    /// Joins publication on the original receiver stream and records observation in an event
    /// retained through acknowledgment.
    void Observe(CUstream destination, CUevent completion);
    /// Requires completed receiver observation of the exact generation before another turn can
    /// start.
    void Acknowledge();
    /// Clears a rejected turn after the caller has drained both participating streams.
    void DiscardSettled() noexcept;
    /// Revokes both pool states and their shared foreign write mapping.
    void Quarantine() noexcept;
    /// Rechecks both endpoints and the foreign mapping for continued publication authority.
    [[nodiscard]] bool current() const noexcept;
    /// Releases an idle mapping or quarantines the endpoints and returns false.
    [[nodiscard]] bool Close() noexcept;

  private:
    struct Mapping;
    /// Owns the cross-device mapping and pending generation handshake.
    std::unique_ptr<Mapping> mapping_;
  };

  /// Requires explicit context import to obtain another mapping of the same arena.
  DeviceDmaPool(const DeviceDmaPool&) = delete;
  /// Prevents copying shared range control into an unrelated pool owner.
  DeviceDmaPool& operator=(const DeviceDmaPool&) = delete;
  /// Drops this mapping owner while active leases retain the underlying state.
  ~DeviceDmaPool();
  /// Borrows the physical backing identity shared by all pool imports.
  [[nodiscard]] const DmaBacking& backing() const noexcept;
  /// Returns current device facts with a revocation reason if physical custody failed.
  [[nodiscard]] DmaCapability capability() const;
  /// Reinspects a live exporter and revokes the pool if its identity has changed.
  [[nodiscard]] DmaCapability Recheck();
  /// Checks local admission and the shared failure latch without inspecting free capacity.
  [[nodiscard]] bool available() const noexcept;
  // A producer reservation may include independently retained full source
  // generations. Leave two fresh independent slots for overlapping replacement
  // when requested, or the caller's single release-before-next credit.
  // Retained generations keep their tickets, physical addresses and readers.
  /// Reserve capture windows with an independent retention limit below the window count. Requesting
  /// up to two callback credits also checks occupancy.
  [[nodiscard]] CaptureReservation ReserveCapture(std::uint32_t windows,
                                                  std::uint32_t independent = 0,
                                                  unsigned callbacks = 0);
  /// Reserves a validated writer or returns empty on pressure, preserving foreground capacity for
  /// preload requests.
  [[nodiscard]] Lease Reserve(const DmaRequest&, bool preload = false);
  /// Tries to claim a whole frame, optional conversion slot and callback credits together without
  /// waiting.
  [[nodiscard]] bool ReserveCaptureFrame(const DmaRequest& source, Lease& writer,
                                         Lease* conversion = nullptr);
  /// Classifies the result of admitting a complete set of logical source extents.
  enum class Admission : std::uint8_t {
    /// The group was rolled back because current availability prevented admission.
    Pressure,
    /// The request cannot fit even with every background slot empty.
    Impossible,
    /// All requested extents were acquired as complete cache hits.
    Cached,
    /// At least one requested extent requires initialization by the caller.
    Write
  };
  /// Acquire all fragments of one extent as hits or writers. Supply one empty lease per request.
  /// Return no leases on pressure or impossible placement.
  [[nodiscard]] Admission AcquireGroup(std::span<const DmaRequest>, std::span<Lease>);
  // Each length names one independently digest-verified extent. Pin all
  // complete hits under the same admission gate before allocating misses.
  /// Pins complete cache hits and reserves missing extents atomically, marking each required
  /// writer.
  [[nodiscard]] Admission AcquireGroup(std::span<const DmaRequest>, std::span<Lease>,
                                       std::span<const unsigned> lengths, std::span<bool> writers);
  /// Returns the slot count outside the current capture reservation.
  [[nodiscard]] unsigned background_slots() const noexcept;
  /// Reports cached ranges and actively read CUDA publications after releasing admission.
  void ObserveResidency() const noexcept;
  /// Returns a snapshot of unclaimed local callback records including protected headroom.
  [[nodiscard]] unsigned available_callbacks() const noexcept;
  /// Reports use of the supplied grant when observation is enabled.
  void ObserveConsumer(const DmaGrant& grant) const noexcept;
  /// Wait for callback credits before submitting distinct local leases. Return false on
  /// cancellation and throw if the group exceeds unreserved capacity.
  [[nodiscard]] bool SubmitReaders(std::span<Lease* const>, std::span<DmaAccess>,
                                   std::stop_token = {});
  /// Borrows a matching clean publication or returns empty for unavailable, stale or
  /// presentation-only pixels.
  [[nodiscard]] Lease Acquire(DmaTicket) const noexcept;
  /// Acquires a matching publication including display-only pixels, subject to retained slot
  /// limits.
  [[nodiscard]] Lease AcquireDisplay(DmaTicket) const noexcept;
  /// Claims the sole latest-frame producer role and returns its new nonzero epoch.
  [[nodiscard]] std::uint64_t BeginProducer();
  /// Withdraws the matching epoch and prevents delayed writes from becoming the latest frame.
  [[nodiscard]] bool WithdrawProducer(std::uint64_t epoch) noexcept;
  /// Borrows the newest discoverable frame or its matching clean snapshot while presentation pixels
  /// are hidden.
  [[nodiscard]] Lease Latest() const noexcept;
  /// Returns an unedited exact background cache hit or an empty lease.
  [[nodiscard]] Lease Cached(const DmaRequest&) const noexcept;
  /// Closes a clean publication for editing and may require waiting for existing readers.
  [[nodiscard]] Lease BeginEdit(DmaTicket);
  /// Returns an arena-relative byte offset for a bounded interval of an exclusive submitted lease.
  [[nodiscard]] std::uint32_t WriteOffset(const Lease&, CUdeviceptr, std::uint32_t bytes) const;
  /// Creates another context-local mapping sharing the same backing, range control and controller
  /// budget.
  [[nodiscard]] std::unique_ptr<DeviceDmaPool> ImportContext(const DeviceContext&,
                                                             SliceObservation = {}) const;
  /// Maximum number of physical controller budgets shared by the application.
  static constexpr unsigned kControllers = 4;

  /// Describes one controller's queued operations and aggregate byte demand.
  struct DiskLoad final {
    /// Number of outstanding or requested operations.
    unsigned depth{};
    /// Combined transfer size in bytes for those operations.
    unsigned bytes{};
  };

  /// Groups requested or charged load by registered controller index.
  using DiskLoads = std::array<DiskLoad, kControllers>;

  /// Returns the session's common controller budget owner or this pool when it owns the budget.
  [[nodiscard]] DeviceDmaPool& disk_owner() noexcept { return disk_owner_ ? *disk_owner_ : *this; }

  /// Returns the assigned device ordinal for a registered controller, grouped in pairs.
  [[nodiscard]] unsigned PreferredDevice(unsigned controller) const noexcept {
    return disk_devices_[controller / 2];
  }

  /// Finds or assigns a shared index for a nonzero drive identity and rejects capacity overflow.
  [[nodiscard]] unsigned RegisterDrive(std::array<std::uint8_t, 32> identity);
  /// Charge all controllers together. Return false on budget pressure and throw for a request
  /// exceeding 32 operations or 128 MiB per controller.
  [[nodiscard]] bool TryCharge(const DiskLoads&);
  /// Returns controller charges and quarantines the pool on accounting underflow.
  void ReturnCharge(const DiskLoads&) noexcept;
  /// Installs the fixed arena's GDR registration on demand and rejects revoked backing.
  void PrepareGdr();
  /// Checks whether this thread has the pool's exact CUDA context bound.
  [[nodiscard]] bool current_context() const noexcept;
  // Each registration is retained by the physical reader. Its submissions
  // still require an exact generation lease and checked grant-relative bounds.
  /// Borrows the exporter change descriptor or returns negative one without an active watch.
  [[nodiscard]] int revocation_fd() const noexcept;
  /// Snapshots the shared sequence for a subsequent capacity wait.
  [[nodiscard]] std::uint32_t progress() const noexcept;
  /// Blocks until progress changes, returning false on cancellation or pool revocation.
  [[nodiscard]] bool WaitProgress(std::uint32_t observed, std::stop_token stop = {}) const;
  /// Borrows the active exporter descriptor and rejects CUDA-only backing or revoked access.
  [[nodiscard]] int registration_fd() const;
  /// Borrows the device context owning the pool's local addresses.
  [[nodiscard]] const DeviceContext& context() const;
  /// Latches the first shared device error and wakes blocked participants.
  void Quarantine(cudaError_t failure = cudaErrorUnknown) noexcept;

private:
  friend class DeviceDmaSession;
  friend class DeviceDmaChild;
  /// Creates or imports a physical pool, allowing startup fallback only for a safely retired
  /// founding allocation.
  DeviceDmaPool(int ordinal, DmaCapability facts, const DmaBacking* backing = nullptr,
                common::io::ScopedFd dma = {}, common::io::ScopedFd control = {},
                const DeviceContext* context = nullptr, std::shared_ptr<State> parent = {});
  /// Accounts a pinned reader against the retained-slot limit while admission is held.
  [[nodiscard]] Lease RetainLocked(const DmaGrant&) const noexcept;
  /// Places a validated writer under admission while respecting capture and preload reservations.
  [[nodiscard]] Lease ReserveLocked(const DmaRequest&, bool);
  /// Searches ordinary slots for a matching unedited publication under the admission gate.
  [[nodiscard]] Lease CachedLocked(const DmaRequest&) const noexcept;
  /// Requires exclusive ownership before closing this context and quarantines remaining aliases on
  /// failure.
  [[nodiscard]] bool Settle() noexcept;
  /// Returns the latched cross-process device error or zero without an observed failure.
  [[nodiscard]] std::uint32_t SharedFailure() const noexcept;
  /// Borrows the current backing descriptor or returns negative one when admission has lapsed.
  [[nodiscard]] int TryShareDescriptor() const noexcept;
  /// Returns a shareable borrowed descriptor and throws after revocation.
  [[nodiscard]] int ShareDescriptor() const;
  /// Borrows the sealed control descriptor paired with this arena's physical identity.
  [[nodiscard]] int ControlDescriptor() const noexcept;
  /// Shares context-local event tracking and physical mapping lifetime with active leases.
  std::shared_ptr<State> state_;
  /// Retains the first pool when this device borrows its controller budget.
  std::shared_ptr<DeviceDmaPool> disk_owner_;
  /// Maps pairs of controller indices to preferred execution devices.
  std::array<unsigned, 2> disk_devices_{};
};

/// Pins a source generation for image consumption independently of the originating capture session.
struct DmaImageRead final {
  // The bounded set of physical readers also bounds live control blocks.
  // Recycle their storage across workers, including the final alias return.
  /// Allocates shared reader state from a synchronized recyclable pool for each template
  /// specialization.
  template <class T, class... Args>
  [[nodiscard]] static std::shared_ptr<T> Retain(Args&&... args) {
    static std::pmr::synchronized_pool_resource storage;
    return std::allocate_shared<T>(std::pmr::polymorphic_allocator<T>{&storage},
                                   std::forward<Args>(args)...);
  }

  /// Borrows the issuing application pool, which must outlive physical use.
  DeviceDmaPool* owner{};
  /// Retains read access to the exact published source generation.
  DeviceDmaPool::Lease lease;
  /// Context-local GPU address associated with this physical reader.
  CUdeviceptr address{};

  /// Requires a pool, nonzero address and a live lease ready for consumption.
  [[nodiscard]] explicit operator bool() const noexcept {
    return owner && lease && address && lease.ready();
  }
};
}  // namespace mmltk::frameworks::gpu
