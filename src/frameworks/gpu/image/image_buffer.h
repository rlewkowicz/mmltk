#pragma once
#include <cstddef>
#include <cstdint>
#include <array>
#include <atomic>
#include <functional>
#include <exception>
#include <memory>
#include "device_context.h"
#include "image_source_binding.h"
#include "image_types.h"
#include "image_workspace.h"

namespace mmltk::frameworks::gpu {
class ImageProductRetirement;
class BorrowedImageProductReadView;
class ImageProductReadCompletion;

/// Owns one context-bound execution stream and tracks asynchronous image work through settlement.
class ImageStream final {
public:
  /// Creates a backend stream and rejects a null handle.
  explicit ImageStream(DeviceContext);
  /// Closes the stream while retaining any callback whose completion remains uncertain.
  ~ImageStream();
  /// Forbids a second owner of the same native stream.
  ImageStream(const ImageStream&) = delete;
  /// Prevents copying responsibility for pending stream work.
  ImageStream& operator=(const ImageStream&) = delete;
  /// Transfers the stream, any pending notification and prior execution errors.
  ImageStream(ImageStream&&) noexcept;
  /// Closes this stream before accepting the incoming handle and settlement state.
  ImageStream& operator=(ImageStream&&) noexcept;
  /// Waits for execution and throws if completion is uncertain or work failed.
  void Synchronize();
  /// Enqueues zeroing of a plane on this stream.
  void ClearPlane(const ImagePlaneView&);
  /// Orders subsequent work after a valid product's completion event on the same backend.
  void Await(const BorrowedImageProductReadView&);
  /// Orders sampling after the borrowed workspace's producer has finished.
  void Await(const BorrowedImageWorkspace&);
  /// Reports physical completion separately from accumulated execution or notification failures.
  [[nodiscard]] ImageCopyBackend::StreamSettlement Settle() noexcept;
  /// Marks the current stream position with the supplied backend event.
  void Record(std::uintptr_t event);
  /// Makes subsequent stream work depend on a recorded event.
  void AwaitEvent(std::uintptr_t event);
  /// Register one nonempty wake callback. Avoid CUDA and reentering settlement from the callback.
  /// Settle before registering another.
  void Notify(std::function<void()>);
  /// Settles submitted work before propagating the initiating error and any execution failure.
  [[noreturn]] void RethrowAfterSettlement(std::exception_ptr);

  /// Returns the borrowed backend stream handle, zero after ownership transfer.
  [[nodiscard]] std::uintptr_t native_handle() const noexcept { return stream_; }

private:
  struct NotificationState;
  /// Destroys the handle or retains callback resources when physical completion cannot be proved.
  void Close() noexcept;
  /// Keeps the stream's device and backend alive.
  DeviceContext context_;
  /// Native submission target cleared when ownership moves.
  std::uintptr_t stream_ = 0U;
  /// Preserves execution errors across repeated attempts to establish completion.
  std::exception_ptr settlement_failure_;
  /// Pins callback storage until the registered function has returned.
  std::shared_ptr<NotificationState> notification_;
  friend class ImageBuffer;
  friend class ImageProductBuffer;
};

/// Keep the plane stable until release or quarantine. Release its shared locks on the acquiring
/// thread.
class BorrowedImageReadView final {
public:
  /// Creates an empty read with no storage pinned.
  BorrowedImageReadView() noexcept;
  /// Releases the plane lease and its share of any product transaction.
  ~BorrowedImageReadView();
  /// Requires a fresh borrow to acquire another independent plane read.
  BorrowedImageReadView(const BorrowedImageReadView&) = delete;
  /// Prevents duplication of the lease protecting this revision.
  BorrowedImageReadView& operator=(const BorrowedImageReadView&) = delete;
  /// Transfers read access without unlocking the plane.
  BorrowedImageReadView(BorrowedImageReadView&&) noexcept;
  /// Releases the previous borrow and takes over the incoming plane lock.
  BorrowedImageReadView& operator=(BorrowedImageReadView&&) noexcept;
  /// Checks for a live, published plane whose storage remains available.
  [[nodiscard]] bool valid() const noexcept;
  /// Returns the source device ordinal, or negative one for an unavailable plane.
  [[nodiscard]] int device() const noexcept;
  /// Tests whether the live plane belongs to the supplied device context.
  [[nodiscard]] bool UsesContext(const DeviceContext&) const noexcept;
  /// Returns the owning device context or throws for an invalid read.
  [[nodiscard]] DeviceContext context() const;
  /// Returns the captured publication revision or zero when unavailable.
  [[nodiscard]] std::uint64_t revision() const noexcept;
  /// Returns the borrowed pixels and geometry, or an empty view if invalid.
  [[nodiscard]] ImagePlaneView plane() const noexcept;
  /// Returns a lease-bound pointer for typed sources and null otherwise.
  [[nodiscard]] const ImageSourceBinding* source() const noexcept;
  /// Exposes source metadata for the lease lifetime and rejects an expired read.
  [[nodiscard]] const ImageSourceBinding& binding() const;
  /// Blocks reuse of the plane and any typed source pool before releasing locks. Terminal custody
  /// retains the storage and permits finite shutdown.
  void Quarantine() noexcept;

private:
  struct Lease;
  /// Adopts a prepared lease without reacquiring read access.
  explicit BorrowedImageReadView(std::unique_ptr<Lease>) noexcept;
  /// Owns the lock and storage keeping this plane stable.
  std::unique_ptr<Lease> lease_;
  friend class ImageBuffer;
  friend class ImageProductBuffer;
  friend class ImageProductReadCompletion;
};

/// Reuses device and host staging capacity across successive single-plane publications.
class ImageBuffer final {
public:
  struct State;
  /// Establishes an empty plane on the selected device.
  explicit ImageBuffer(DeviceContext);
  /// Waits for outstanding plane readers before relinquishing the buffer.
  ~ImageBuffer();
  /// Disallows copying a writable publication owner.
  ImageBuffer(const ImageBuffer&) = delete;
  /// Prevents replacing storage with a shared writable alias.
  ImageBuffer& operator=(const ImageBuffer&) = delete;
  /// Transfers the allocation and revision without disturbing current readers.
  ImageBuffer(ImageBuffer&&) noexcept;
  /// Drains this buffer's readers before adopting the incoming storage.
  ImageBuffer& operator=(ImageBuffer&&) noexcept;
  /// Submit nonzero dimensions on the owning stream, publishing after event recording. A failed
  /// submission leaves the revision zero.
  void Write(ImageStream&, ImagePlaneKind, std::uint32_t width, std::uint32_t height,
             const std::function<void(ImagePlaneView, std::uintptr_t)>&);
  /// Consumes a distinct same-backend borrow and returns the transfer path after receiver
  /// settlement.
  [[nodiscard]] ImageCopyPath CopyFrom(ImageStream&, BorrowedImageReadView);
  /// Serialize new borrows with writes. A successful borrow holds the plane lock until release or
  /// quarantine.
  [[nodiscard]] BorrowedImageReadView Borrow() const;
  /// Returns the allocated row capacity in pixels.
  [[nodiscard]] std::uint32_t capacity_width() const noexcept;
  /// Returns the allocated vertical capacity in rows.
  [[nodiscard]] std::uint32_t capacity_height() const noexcept;
  /// Returns the retained host transfer capacity in bytes.
  [[nodiscard]] std::size_t staging_capacity_bytes() const noexcept;
  /// Return the last published revision, zero before publication or during invalidation. Quarantine
  /// does not clear it.
  [[nodiscard]] std::uint64_t revision() const noexcept;

private:
  /// Shares plane storage with readers until the last lease ends.
  std::shared_ptr<State> state_;
  friend class ImageProductBuffer;
};
/// Selects the set of planes published together under one generation.
enum class ImageProductLayout : std::uint8_t {
  /// Publishes only the original image.
  Clean,
  /// Pairs the original image with a separate semantic overlay.
  CleanAndSemantic,
};  // CLEANUP-IGNORE: Single-plane and product borrows are separate move-only resource views with different lease

// ownership.
/// Pin a coherent publication. Release the locks on the borrowing thread or hand them to
/// ImageProductReadCompletion there.
class BorrowedImageProductReadView final {
public:
  /// Creates a product read with no planes or transaction.
  BorrowedImageProductReadView() noexcept;
  /// Releases remaining plane reads and its share of the product transaction.
  ~BorrowedImageProductReadView();
  /// Keeps the captured set of plane leases move-only.
  BorrowedImageProductReadView(const BorrowedImageProductReadView&) = delete;
  /// Disallows duplicating another product's transaction and plane locks.
  BorrowedImageProductReadView& operator=(const BorrowedImageProductReadView&) = delete;
  /// Transfers the complete publication borrow without reacquiring any lock.
  BorrowedImageProductReadView(BorrowedImageProductReadView&&) noexcept;
  /// Drops the current borrow before adopting the incoming set of reads.
  BorrowedImageProductReadView& operator=(BorrowedImageProductReadView&&) noexcept;
  /// Requires a published generation with all planes intact and available to the caller.
  [[nodiscard]] bool valid() const noexcept;
  /// Returns the captured layout's plane count, unchanged by extracting a plane.
  [[nodiscard]] std::size_t plane_count() const noexcept;
  /// Returns a borrowed plane by zero-based index or throws if out of range.
  [[nodiscard]] const BorrowedImageReadView& plane(std::size_t) const;
  /// Extracts an indexed plane with its transaction lifetime and rejects an invalid index.
  [[nodiscard]] BorrowedImageReadView TakePlane(std::size_t) &&;
  /// Marks each captured plane unsafe for further reuse.
  void Quarantine() noexcept;

private:
  struct Lease;
  /// Adopts a product transaction before populating the per-plane leases.
  explicit BorrowedImageProductReadView(std::shared_ptr<Lease>) noexcept;
  /// Shares the generation lock with any individually extracted plane.
  std::shared_ptr<Lease> lease_;
  /// Retains clean and optional semantic reads in layout order.
  std::array<BorrowedImageReadView, 2U> planes_{};
  /// Tracks the number of slots belonging to this borrow.
  std::size_t count_ = 0U;
  friend class ImageProductBuffer;
  friend class ImageStream;
  friend class ImageProductReadCompletion;
};

/// Converts thread-owned read locks into counted access releasable from a receiver callback.
/// Construct and destroy on the borrowing thread. Retain the owner through receiver settlement. The
/// callback releases counted access without destroying GPU resources.
class ImageProductReadCompletion final {
public:
  /// Consumes an intact borrow and registers receiver access before unlocking on this thread.
  explicit ImageProductReadCompletion(BorrowedImageProductReadView&&);
  /// Terminates if neither completion nor quarantine has resolved the receiver read.
  ~ImageProductReadCompletion();
  /// Prohibits duplicating a counted receiver obligation.
  ImageProductReadCompletion(const ImageProductReadCompletion&) = delete;
  /// Keeps each pending receiver access bound to its original completion object.
  ImageProductReadCompletion& operator=(const ImageProductReadCompletion&) = delete;
  /// Releases counted access once the receiver has finished reading.
  void Complete() noexcept;
  /// Disables source reuse before releasing an unresolved receiver read.
  void Quarantine() noexcept;
  /// Reports whether the caller still owes a completion or quarantine decision.
  [[nodiscard]] bool pending() const noexcept;

private:
  /// Decrements the receiver count and wakes waiting writers and availability observers.
  void ReleaseAccess() noexcept;
  /// Keeps physical storage alive beyond callback completion until this owner is destroyed.
  BorrowedImageProductReadView source_;
  /// Allows exactly one caller to claim responsibility for resolving the read.
  std::atomic_bool pending_{false};
  /// Retains the wake-only callback captured at handoff.
  std::shared_ptr<const std::function<void()>> available_;
};

/// Publishes clean and optional semantic pixels atomically while coordinating workspace and
/// receiver access.
class ImageProductBuffer final {
public:
  /// Creates the selected layout and optionally registers its lifetime with a retirement tracker.
  ImageProductBuffer(DeviceContext, ImageProductLayout,
                     std::shared_ptr<ImageProductRetirement> = {});
  /// Normally drains transaction and receiver reads unless retirement was delegated to borrowers.
  ~ImageProductBuffer();
  /// Preserves a single writer for the product's publication sequence.
  ImageProductBuffer(const ImageProductBuffer&) = delete;
  /// Disallows sharing writable state by copy assignment.
  ImageProductBuffer& operator=(const ImageProductBuffer&) = delete;
  /// Keeps the product owner stable while pool slots and workspaces refer to it.
  ImageProductBuffer(ImageProductBuffer&&) = delete;
  /// Prevents moving another product into an occupied pool slot.
  ImageProductBuffer& operator=(ImageProductBuffer&&) = delete;
  /// Enqueues drawing on the supplied stream with an empty semantic view for clean-only layouts.
  using ProductSubmit =
      std::function<void(ImagePlaneView clean, ImagePlaneView semantic, std::uintptr_t stream)>;
  /// Submit the layout's active planes at nonzero dimensions and record their completion under the
  /// next generation.
  void Publish(ImageStream&, std::uint32_t, std::uint32_t, ProductSubmit);
  /// Initializes a cleared receiver-only plane on the same stream as the transfer.
  using MissingPlaneSubmit = std::function<void(ImagePlaneView, std::uintptr_t stream)>;
  /// Returns per-plane copy paths and requires an initializer for absent planes and matching
  /// geometry for clean reuse. Initialization joins the same completion boundary as the copies.
  [[nodiscard]] std::array<ImageCopyPath, 2U> CopyFrom(ImageStream&, BorrowedImageProductReadView,
                                                       MissingPlaneSubmit = {},
                                                       bool preserve_clean = false);
  /// Borrows the entire publication or returns empty during editing or when any plane is
  /// unavailable.
  [[nodiscard]] BorrowedImageProductReadView Borrow() const;
  /// Tries to borrow matching finalized pixels without waiting for the transaction or plane locks.
  [[nodiscard]] BorrowedImageWorkspace BorrowWorkspace() const;
  /// Snapshots workspace identity and source pool without blocking, returning empty on contention
  /// or missing publication.
  [[nodiscard]] ImageWorkspaceObservation ObserveWorkspace() const;
  /// Wait for the pending draw and settle the current workspace. Background restoration has
  /// separate retirement accounting.
  [[nodiscard]] ImageStreamSettlement SettleWorkspace() noexcept;
  /// Returns the plane arrangement fixed at construction.
  [[nodiscard]] ImageProductLayout layout() const noexcept;
  /// Reports the clean plane's allocated width in pixels.
  [[nodiscard]] std::uint32_t capacity_width() const noexcept;
  /// Reports the number of rows available in clean storage.
  [[nodiscard]] std::uint32_t capacity_height() const noexcept;
  /// Returns the largest retained staging allocation among the planes in bytes.
  [[nodiscard]] std::size_t staging_capacity_bytes() const noexcept;
  /// Totals physical product and workspace capacity, including retained allocations and edit
  /// history.
  [[nodiscard]] ImageStorageFootprint StorageFootprint() const noexcept;
  /// Returns the visible product generation or zero while invalidated.
  [[nodiscard]] std::uint64_t revision() const noexcept;

private:
  friend class ImageWorkspace;
  /// Copies the covered display region and borrows the result solely for workspace finalization.
  [[nodiscard]] BorrowedImageProductReadView CopyDisplayFrom(ImageStream&,
                                                             BorrowedImageProductReadView,
                                                             ImageWorkspaceCoverage);
  /// Installs externally owned pixels in empty clean-only storage and retains custody with its byte
  /// charge.
  void AdoptExternalPlane(std::shared_ptr<void> custody, std::size_t bytes, ImagePlaneView);
  friend class ImageProductPool;
  /// Attaches an admitted workspace and finalizer, returning false when active work prevents
  /// replacement.
  [[nodiscard]] bool ConfigureWorkspace(std::shared_ptr<ImageWorkspace>, ImageWorkspaceFinalize);
  /// Tries to preserve aliased pixels and detach, returning false while work or reservations
  /// intervene.
  [[nodiscard]] bool DetachWorkspace(ImageStream&, const std::shared_ptr<ImageWorkspace>&);
  /// Tracks damage and prepares display output, allowing a candidate to report edit refusal before
  /// selection.
  void FinalizeWorkspace(ImageWorkspaceCoverage = {}, bool candidate = false);
  /// Returns the saved recoverable edit failure or an empty exception pointer.
  [[nodiscard]] std::exception_ptr EditRefusal() const noexcept;
  /// Processes available edits, workspace completions and deferred release requests, propagating
  /// terminal errors.
  void CompleteWorkspace();
  /// Requests cancellation and retires direct sampling once transaction access permits.
  void RetireEdit() noexcept;
  /// Consumes a finished draw, optionally waiting, and publishes only if still current.
  void CompleteEdit(bool wait);
  /// Reports whether a draw result still awaits processing.
  [[nodiscard]] bool EditPending() const noexcept;
  friend class BorrowedImageProductReadView;
  friend class ImageStream;
  /// Marks the selected generation transparent and rejects stale or zero revisions.
  void MarkTransparent(std::uint64_t);
  /// Submits a specified nonzero revision with optional clearing or compatible typed clean input.
  void PublishAs(ImageStream&, std::uint32_t, std::uint32_t, std::uint64_t, bool, ProductSubmit,
                 ImageSourceBinding source = {});
  /// Snapshots active plane allocations under the publication lock.
  [[nodiscard]] std::array<ImageAllocation, 2U> Allocations() const;
  /// Copies selected planes at a supplied revision, issuing the next generation when zero.
  [[nodiscard]] std::array<ImageCopyPath, 2U> CopyFromAs(
      ImageStream&, BorrowedImageProductReadView, MissingPlaneSubmit, std::uint64_t,
      bool preserve_clean = false, ImagePlanePreservation = ImagePlanePreservation::All,
      const ImageWorkspaceCoverage* display_coverage = nullptr);
  /// Tries exclusive access and throws for quarantined storage or an unsettled source.
  [[nodiscard]] bool writable() const;
  /// Attempts physical reservations where available and leaves unavailable workspaces for
  /// write-time detachment.
  [[nodiscard]] bool ReserveWorkspaceWrite();
  /// Releases any held raw and display write reservations.
  void CancelWorkspaceWrite() noexcept;
  /// Releases typed input once readers and edits drain, deferring a busy request.
  void DiscardSource() noexcept;
  /// Reports whether quarantine has disabled any product plane.
  [[nodiscard]] bool terminal() const noexcept;
  /// Tests whether the read lease originated from this product.
  [[nodiscard]] bool Owns(const BorrowedImageProductReadView&) const noexcept;
  /// Installs a wake-only sink that must avoid CUDA and synchronous product work on callback
  /// threads.
  void SetAvailabilitySink(std::shared_ptr<const std::function<void()>>);

  /// Lets retained readers finish retirement without blocking the product destructor.
  void DeferReleaseToReaders() noexcept { deferred_release_ = true; }
  struct State;
  /// Keeps the transaction, storage and editing state alive across external borrows.
  std::shared_ptr<State> state_;
  /// Selects reader-managed retirement instead of waiting during destruction.
  bool deferred_release_ = false;
};
}  // namespace mmltk::frameworks::gpu
