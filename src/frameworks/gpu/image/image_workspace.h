#pragma once
#include <cuda_runtime_api.h>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <utility>
#include "common/io/scoped_fd.h"
#include "image_source_binding.h"
#include "image_types.h"
#include "frameworks/gpu/cuda/device_execution.h"

namespace mmltk::frameworks::gpu {
class DeviceContext;
class DeviceDmaPool;
class ImageStream;
class ImageProductBuffer;
class ImageProductRetirement;
class BorrowedImageProductReadView;
class ImageProductReadCompletion;
class ImportedImageBuffer;

namespace test_support {
/// Allows workspace fixtures to inject allocation operations at the private construction boundary.
struct ImageWorkspaceTestAccess;
}  // namespace test_support

/// Describes the device, geometry and allocation constraints required to import a display image.
struct ImageWorkspaceLayout final {
  /// Nonzero device lifetime identifier checked during admission.
  std::uint64_t device_incarnation = 0U;
  /// Physical device UUID used to match display and sampling storage.
  std::array<std::uint8_t, 16U> device_uuid{};
  /// Nonnegative display device ordinal used for execution.
  int device = -1;
  /// Maximum image width in pixels, limited to a positive signed 32-bit extent.
  std::uint32_t width = 0U;
  /// Maximum image height in rows, limited to a positive signed 32-bit extent.
  std::uint32_t height = 0U;
  /// Row stride in bytes, including any padding after RGBA texels.
  std::size_t pitch_bytes = 0U;
  /// Byte offset of the first image row within the allocation.
  std::size_t offset_bytes = 0U;
  /// Backing size in bytes covering the offset and all pitched rows.
  std::size_t required_allocation_bytes = 0U;
  /// Required nonzero power-of-two allocation alignment in bytes.
  std::size_t alignment_bytes = 0U;
  /// Indicates that the imported memory is dedicated to this image.
  bool dedicated = false;
  /// Allows display sampling from compatible typed source storage.
  bool direct_sampling = false;
  /// Pixel encoding of the workspace, currently restricted to eight-bit RGBA.
  ImageFormat format = ImageFormat::Rgba8;
  /// Checks device identity, pixel extent, alignment and overflow-safe bounds for the import.
  [[nodiscard]] bool valid() const noexcept;
  /// Compares all layout and import requirements, including device incarnation.
  constexpr bool operator==(const ImageWorkspaceLayout&) const noexcept = default;
};

/// Describes a half-open damage rectangle in pixel coordinates.
struct ImageWorkspaceRegion final {
  /// Inclusive left edge in pixels.
  std::int32_t x1 = 0;
  /// Inclusive top edge in pixel rows.
  std::int32_t y1 = 0;
  /// Exclusive right edge in pixels.
  std::int32_t x2 = 0;
  /// Exclusive bottom edge in pixel rows.
  std::int32_t y2 = 0;
  /// Tests whether all four pixel boundaries coincide.
  constexpr bool operator==(const ImageWorkspaceRegion&) const noexcept = default;
};

/// Identifies image contents independently of the physical workspace displaying them.
struct ImageWorkspaceContent final {
  /// Stable identifier of the product's clean allocation owner.
  std::uint64_t owner = 0U;
  /// Publication generation issued by that owner.
  std::uint64_t revision = 0U;
  /// Requires both product ownership and publication generation to match.
  constexpr bool operator==(const ImageWorkspaceContent&) const noexcept = default;

  /// Requires nonzero values for both owner and revision.
  [[nodiscard]] constexpr bool valid() const noexcept { return owner != 0U && revision != 0U; }
};

/// Specifies full-image work by default or changes relative to a known allocation baseline.
struct ImageWorkspaceCoverage {
  /// Names the exact physical allocation for which partial updates are valid.
  std::uint64_t allocation_identity = 0U;
  /// Borrows pixel rectangles for the duration of the update.
  std::span<const ImageWorkspaceRegion> regions{};
  /// Requires the complete logical image to be initialized when true.
  bool full_image = true;
  /// Identifies completed content preserved outside the supplied regions.
  ImageWorkspaceContent baseline{};
};

/// Lets a finalizer report whether its submissions preserve pixels outside the logical extent.
struct ImageWorkspaceFinalizeCoverage final : ImageWorkspaceCoverage {
  // Output set by the finalizer only after it submits all its writes. An
  // unannotated callback may write anywhere in the allocation.
  /// Set only after all submitted writes are known to stay inside the logical image.
  bool writes_within_extent = false;
};

// Bounded raw-allocation history lets either physical display allocation
// accumulate all changes since its own completed content. An unknown baseline,
// source replacement or history overflow conservatively initializes the image.
/// Retains bounded revision history so each display allocation can catch up independently.
class ImageWorkspaceDamage final {
public:
  /// Appends a valid changed publication and copies its damage into bounded storage.
  void Record(ImageWorkspaceContent, ImageWorkspaceCoverage) noexcept;
  /// Returns regions borrowed until the next query or requests a full redraw for discontinuous
  /// history.
  [[nodiscard]] ImageWorkspaceCoverage Since(ImageWorkspaceContent, ImageWorkspaceContent,
                                             std::uint64_t allocation) noexcept;

private:
  /// Accumulates damaged pixels without allocating and conservatively widens coverage on overflow.
  class Regions final {
  public:
    /// Merges overlapping or rectangular adjoining regions, ignoring empty input.
    void Insert(ImageWorkspaceRegion) noexcept;
    /// Borrows the accumulated bounds, including one empty rectangle when no work was recorded.
    [[nodiscard]] std::span<const ImageWorkspaceRegion> Coverage() const noexcept;

  private:
    /// Stores up to eight bounds before falling back to a single enclosing rectangle.
    std::array<ImageWorkspaceRegion, 8U> rectangles_{};
    /// Number of occupied rectangle slots.
    std::size_t count_ = 0U;
    /// Directs further inserts into the enclosing rectangle after capacity overflow.
    bool coarsened_ = false;
  };

  /// Associates one publication transition with the pixels needing refresh.
  struct Change final {
    /// Required starting content for replaying this transition.
    ImageWorkspaceContent before{};
    /// Content reached after the recorded refresh.
    ImageWorkspaceContent after{};
    /// Bounds of partial changes across this transition.
    Regions regions{};
    /// Forces a full redraw if a query crosses this change.
    bool full = true;
  };

  /// Circular history retaining at most 64 publication transitions.
  std::array<Change, 64U> changes_{};
  /// Slot to replace on the next distinct publication.
  std::size_t next_ = 0U;
  /// Number of retained transitions available for replay.
  std::size_t count_ = 0U;
  /// Guards against recording the same publication twice consecutively.
  ImageWorkspaceContent newest_{};
  /// Owns the temporary regions borrowed by the latest coverage query.
  Regions accumulated_{};
};

/// Submits display output on the provided stream and reports bounded writes through the coverage
/// argument.
using ImageWorkspaceFinalize =
    std::function<void(ImagePlaneView clean, ImagePlaneView semantic, ImagePlaneView destination,
                       ImageWorkspaceFinalizeCoverage&, std::uintptr_t stream)>;

/// Owns one physical display allocation, its producer mappings and transfer storage across product
/// generations.
class ImageWorkspace final {
  class Owner;

public:
  /// Snapshots physical access and local reservations without granting read or write ownership.
  struct AccessObservation final {
    /// Packed physical access role, epoch and revocation flag.
    std::uint64_t access = 0U;
    /// Published generation observed alongside the access word.
    std::uint64_t generation = 0U;
    /// Reports whether display scheduling still holds the allocation.
    bool display_held = false;
    /// Indicates that a producer or display has claimed physical writing.
    bool write_reserved = false;
    /// Indicates that finalization still retains a source read.
    bool completion_pending = false;
  };

  /// Returns an access snapshot for inspection without claiming the allocation.
  [[nodiscard]] AccessObservation ObserveAccess() const noexcept;

  /// Observes eventual resource release without keeping workspace storage alive.
  class Retirement final {
  public:
    /// Separates physical release progress from responsibility for reporting the outcome.
    struct Result final {
      /// Signals that release has finished or terminal retention has been installed.
      bool complete = false;
      /// Grants this observer responsibility for reporting any operation failure.
      bool claimed = false;
      /// Carries the physical completion status and any release error.
      ImageStreamSettlement settlement{};
    };

    /// Creates an observation with no pending allocation.
    Retirement() noexcept = default;
    /// Returns current status and claims error reporting once release is complete.
    [[nodiscard]] Result TakeResult() const noexcept;
    /// Assigns eventual release accounting to the attached producer or leaves it with the observer
    /// on rejection.
    [[nodiscard]] bool TransferToProducer() const noexcept;
    /// Registers a wake callback for attachment or release, including already visible transitions.
    void SetWake(std::shared_ptr<const std::function<void()>>) const noexcept;

  private:
    /// Tracks the selected allocation's release through its independent owner.
    explicit Retirement(std::shared_ptr<Owner> owner) noexcept : owner_(std::move(owner)) {}

    /// Retains accounting after physical workspace destruction.
    std::shared_ptr<Owner> owner_;
    friend class ImageWorkspace;
  };

  /// Creates an unadmitted workspace with validated layout and optional display execution context.
  [[nodiscard]] static std::shared_ptr<ImageWorkspace> Create(DeviceContext, ImageWorkspaceLayout,
                                                              std::optional<DeviceExecution> = {});
  /// Settles outstanding work and reports release or terminal retention through retirement
  /// observers.
  ~ImageWorkspace() noexcept;
  /// Keeps exclusive responsibility for the physical workspace in one shared object.
  ImageWorkspace(const ImageWorkspace&) = delete;
  /// Disallows overwriting the allocation and access gate with another workspace's state.
  ImageWorkspace& operator=(const ImageWorkspace&) = delete;
  /// Borrows the fixed import layout for this workspace's lifetime.
  [[nodiscard]] const ImageWorkspaceLayout& layout() const noexcept;
  /// Returns the stable physical allocation identifier used for admission and partial updates.
  [[nodiscard]] std::uint64_t identity() const noexcept;
  /// Obtains release accounting that remains valid after the workspace itself is destroyed.
  [[nodiscard]] Retirement ObserveRetirement() const noexcept;
  /// Returns the required backing size in bytes from the import layout.
  [[nodiscard]] std::size_t allocation_bytes() const noexcept;
  /// Counts device and pinned transfer storage without double-counting aliased backing.
  [[nodiscard]] ImageStorageFootprint StorageFootprint() const noexcept;
  /// Returns an owned close-on-exec duplicate for mapping the access record or throws on failure.
  [[nodiscard]] mmltk::common::io::ScopedFd ExportAccessDescriptor() const;
  /// Checks for an admitted writable physical role with no display hold, without reserving it.
  [[nodiscard]] bool WriteAvailable() const noexcept;
  /// Reports whether finalization still needs to settle a source read.
  [[nodiscard]] bool FinalizationPending() const noexcept;
  /// Try a physical write claim without waiting. Return false on contention or unavailability and
  /// throw on epoch exhaustion.
  [[nodiscard]] bool ReserveWrite();
  /// Claims a physical write and retains a display hold through subsequent publication.
  [[nodiscard]] bool ReserveDisplayWrite();
  /// Classifies a requested product relative to the current display reservation.
  enum class DisplayWriteState : std::uint8_t {
    /// The display holds no reservation on this allocation.
    Unreserved,
    /// The requested identity is invalid or belongs to different display work.
    Mismatched,
    /// The matching output is waiting for stream settlement.
    Finalizing,
    /// The display holds completed pixels for the requested identity.
    Complete
  };
  /// Distinguishes a matching completed image from outstanding, absent or unrelated display work.
  [[nodiscard]] DisplayWriteState DisplayWriteFor(ImageWorkspaceContent) const noexcept;
  /// Drops the display hold, cancels any unsubmitted write and wakes eligible users.
  void CancelDisplayWrite() noexcept;
  /// Releases a product attachment and rejects a conflicting nonzero owner.
  void Detach(std::uint64_t product_owner);
  /// Returns the attached product identifier or zero while detached.
  [[nodiscard]] std::uint64_t product_owner() const noexcept;
  /// Installs a wake callback for display reuse and producer detachment.
  void SetDisplayAvailabilitySink(std::shared_ptr<const std::function<void()>>) noexcept;
  /// Invalidates the previous generation once a reserved write can overwrite its pixels.
  void InvalidateWrite() noexcept;
  /// Cancels a reservation before submission and preserves the previous generation only if
  /// untouched.
  void CancelWrite() noexcept;
  /// Checks whether a physical reader holds the specified nonzero generation.
  [[nodiscard]] bool Acquired(std::uint64_t generation) const noexcept;
  /// Requires retirement proof for the exact revoked read token and generation.
  [[nodiscard]] bool TerminalReadComplete(std::uint64_t generation) const noexcept;
  /// Reports submission for an acquired generation without allowing observer exceptions to escape.
  void ObserveSubmission(std::uint64_t generation, std::uint64_t transfer,
                         std::uint64_t publication) noexcept;
  /// Releases a settled reader, rejecting a mismatched generation or lost physical access.
  void CompleteRead(std::uint64_t generation, std::uint64_t transfer,
                    std::uint64_t publication = 0);
  /// Return the binding for valid content, possibly empty for copied pixels. Throw without a
  /// completed product.
  [[nodiscard]] ImageSourceBinding SampledSource() const;
  /// Requests release of matching sampled pixels once readers, finalization and reservations
  /// permit.
  void RetireSample(ImageWorkspaceContent) noexcept;
  /// Queues one backing descriptor without GPU work, rejecting duplicates and returning false after
  /// retirement.
  [[nodiscard]] bool QueueAllocation(mmltk::common::io::ScopedFd);
  /// Imports matching queued storage once and clears every capacity texel before admitting writers.
  void Admit(std::uint64_t allocation_identity, std::uint64_t device_incarnation);
  /// Reports successful backing import and initialization independently of subsequent withdrawal.
  [[nodiscard]] bool admitted() const noexcept;
  /// Reports withdrawal and revokes outstanding availability when the owner has failed.
  [[nodiscard]] bool retired() const noexcept;
  /// Revokes future external reads while allowing an acquired reader to settle.
  void Withdraw() noexcept;
  /// Returns the completed generation, zero when no publication is available.
  [[nodiscard]] std::uint64_t revision() const noexcept;
  /// Checks that valid stored pixels represent the requested owner and revision.
  [[nodiscard]] bool Contains(ImageWorkspaceContent) const noexcept;
  /// Returns the recorded product identity for evaluating a potential damage baseline.
  [[nodiscard]] ImageWorkspaceContent Content() const noexcept;
  /// Drains local, producer and peer work and reports completion separately from failure.
  [[nodiscard]] ImageStreamSettlement Settle() noexcept;
  /// Returns an admitted RGBA view and rejects empty or oversized pixel extents.
  [[nodiscard]] ImagePlaneView plane(std::uint32_t width, std::uint32_t height) const;
  /// Imports a matching display pool once before admission for direct peer sampling.
  void ConfigurePeerOutput(const DeviceDmaPool&);
  /// Submit display work, expanding invalid partial updates to full coverage. Ignore new
  /// submissions while a previous source is pending.
  void Finalize(BorrowedImageProductReadView, ImageWorkspaceCoverage, const ImageWorkspaceFinalize&,
                ImageSourceBinding presentation = {});
  /// Settles notified work on the execution owner and exposes successful output or propagates
  /// failure.
  void Complete();

private:
  /// Captures display and optional sampled grant details for a transfer and publication.
  ImageReadReceipt ReadReceipt(std::uint64_t transfer, std::uint64_t publication) const;

  /// Isolates attachment, release accounting and failures to a single physical allocation.
  class Owner final {
  public:
    /// Rethrows accumulated failure or rejects a closed allocation.
    void Check() const;
    /// Closes the owner and retains additional cleanup errors alongside previous failures.
    void Failed(std::exception_ptr) noexcept;
    /// Returns the currently latched allocation failure without throwing.
    [[nodiscard]] std::exception_ptr failure() const noexcept;
    /// Records final settlement, accounts to an accepting producer and wakes observers.
    void Released(ImageStreamSettlement) noexcept;
    /// Reports completion and awards the first unclaimed result to the requesting observer.
    [[nodiscard]] Retirement::Result TakeResult() noexcept;
    /// Registers release with the current producer and preserves that assignment through
    /// detachment.
    [[nodiscard]] bool TransferToProducer() noexcept;
    /// Replaces the observer notification and checks immediately for an actionable transition.
    void SetWake(std::shared_ptr<const std::function<void()>>) noexcept;
    /// Identifies the attached slot, zero when the allocation has no producer.
    std::atomic<std::uint64_t> product_owner{0U};

  private:
    /// Protects the failure latch, accounting handoff and wake registration.
    mutable std::mutex mutex_;
    /// Combines failures that prevent safe use of this allocation.
    std::exception_ptr failure_;
    /// Blocks subsequent admission or attachment after owner failure.
    bool closed_ = false;
    /// Distinguishes an available settlement from release still in progress.
    bool release_complete_ = false;
    /// Prevents more than one observer or producer from assuming error reporting.
    bool release_claimed_ = false;
    /// Retains the final physical release outcome for observers.
    ImageStreamSettlement release_result_;
    /// Current producer eligible to accept future release responsibility.
    std::shared_ptr<ImageProductRetirement> attached_producer_;
    /// Retains the producer that accepted responsibility even after its slot detaches.
    std::shared_ptr<ImageProductRetirement> responsible_producer_;
    /// Optional notification for attachment or completed release.
    std::shared_ptr<const std::function<void()>> wake_;
    /// Calls the observer outside the mutex when attached or released, suppressing callback
    /// failures.
    void Wake() const noexcept;
    friend class ImageWorkspace;
  };

  /// Supplies replaceable memory operations for real and fixture-backed workspace imports.
  struct Operations final {
    /// Consumes a backing descriptor to initialize the named allocation in its display context.
    void (*initialize)(ImportedImageBuffer&, DeviceContext, const ImageWorkspaceLayout&,
                       mmltk::common::io::ScopedFd, std::uint64_t);
    /// Attempts import cleanup and reports the CUDA status without throwing.
    cudaError_t (*release)(ImportedImageBuffer&) noexcept;
    /// Creates a producer-context mapping of an existing display allocation.
    std::shared_ptr<ImportedImageBuffer> (*alias)(const ImportedImageBuffer&, DeviceContext);
  };
  struct State;
  /// Retains physical resources together if shutdown cannot prove safe release.
  std::shared_ptr<State> state_;
  /// Initializes the workspace and combines partial construction failures with cleanup errors.
  ImageWorkspace(DeviceContext, ImageWorkspaceLayout, std::optional<DeviceExecution>,
                 const Operations*);
  /// Creates shared ownership with an optional replacement set of import operations.
  [[nodiscard]] static std::shared_ptr<ImageWorkspace> Create(DeviceContext, ImageWorkspaceLayout,
                                                              std::optional<DeviceExecution>,
                                                              const Operations*);
  /// Settles and frees resources or installs terminal retention, returning combined errors.
  [[nodiscard]] std::exception_ptr Release(std::exception_ptr = {}) noexcept;
  /// Checks whether the physical allocation still permits work.
  void CheckOwner() const;
  /// Binds a nonzero product owner and rejects conflicting slot ownership.
  void Attach(std::uint64_t product_owner, std::shared_ptr<ImageProductRetirement>);
  /// Invalidates padding assumptions before granting writable pixels in the producer context.
  [[nodiscard]] ImagePlaneView ProducerPlane(const DeviceContext&, std::uint32_t width,
                                             std::uint32_t height);
  /// Obtains or rebuilds a same-device producer alias under the access lock.
  [[nodiscard]] ImagePlaneView ProducerPlaneLocked(const DeviceContext&, std::uint32_t width,
                                                   std::uint32_t height);
  /// Registers the producer wake callback used by completion and read release.
  void SetAvailabilitySink(std::shared_ptr<const std::function<void()>>) noexcept;
  /// Forgets the copied image's padding proof before potentially unbounded writes.
  void InvalidatePadding() noexcept;
  friend class ImageProductBuffer;
  friend class BorrowedImageWorkspace;
  friend class ImageStream;
  friend struct test_support::ImageWorkspaceTestAccess;
};

/// Pins display pixels and their matching product generation for a consumer.
class BorrowedImageWorkspace final {
public:
  /// Starts without a display allocation or source lease.
  BorrowedImageWorkspace() noexcept;
  /// Drops the paired product and physical workspace borrow.
  ~BorrowedImageWorkspace();
  /// Transfers the display view and its backing lease together.
  BorrowedImageWorkspace(BorrowedImageWorkspace&&) noexcept;
  /// Releases this display borrow before adopting another.
  BorrowedImageWorkspace& operator=(BorrowedImageWorkspace&&) noexcept;
  /// Restricts ownership of each display borrow to one reader object.
  BorrowedImageWorkspace(const BorrowedImageWorkspace&) = delete;
  /// Prevents aliasing another borrow's completion obligation through assignment.
  BorrowedImageWorkspace& operator=(const BorrowedImageWorkspace&) = delete;
  /// Checks that the paired product read is still usable.
  [[nodiscard]] bool valid() const noexcept;
  /// Returns the captured display pixels or an empty view after release.
  [[nodiscard]] ImagePlaneView plane() const noexcept;
  /// Borrows the workspace layout and throws when the source lease is unavailable.
  [[nodiscard]] const ImageWorkspaceLayout& layout() const;
  /// Returns the physical workspace identifier or zero for an invalid borrow.
  [[nodiscard]] std::uint64_t identity() const noexcept;
  /// Returns the captured display generation or zero without a live source.
  [[nodiscard]] std::uint64_t revision() const noexcept;
  /// Returns the backing size in bytes or zero after losing the borrow.
  [[nodiscard]] std::size_t allocation_bytes() const noexcept;
  // Retains allocation and contexts with the existing completion owner. The
  // GPU callback drops only counted access; destroy after callback settlement.
  /// On the borrowing thread, convert a valid borrow to counted access. Complete or quarantine it
  /// before destruction.
  [[nodiscard]] std::unique_ptr<ImageProductReadCompletion> TakeCompletion() &&;

private:
  struct Lease;
  /// Keeps the product read and selected display plane tied to one allocation.
  std::unique_ptr<Lease> lease_;
  /// Accepts only a matching completed product and selects direct or imported pixels accordingly.
  BorrowedImageWorkspace(BorrowedImageProductReadView, std::shared_ptr<ImageWorkspace>);
  friend class ImageProductBuffer;
  friend class ImageStream;
};

/// Snapshots a product's display attachment without reserving its pixels.
struct ImageWorkspaceObservation final {
  /// Identifies the clean plane owner at observation time.
  std::uint64_t product_owner = 0U;
  /// Records the visible product publication paired with the observed workspace.
  std::uint64_t product_revision = 0U;
  /// Retains the observed physical workspace independently of later product replacement.
  std::shared_ptr<ImageWorkspace> workspace{};
  /// Borrows the typed input's pool when available.
  DeviceDmaPool* source_pool{};
};
}  // namespace mmltk::frameworks::gpu
