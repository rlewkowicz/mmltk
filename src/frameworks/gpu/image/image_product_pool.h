#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <exception>
#include <memory>
#include <mutex>
#include <stop_token>
#include <vector>
#include "device_context.h"
#include "image_buffer.h"
#include "image_source_binding.h"
#include "image_types.h"
#include "image_workspace.h"

namespace mmltk::frameworks::gpu {
class ImageProductRetirement;

/// Bound concurrent image output storage while preserving exact revisions held by readers.
class ImageProductPool final {
  struct Admission;
  struct Slot;

public:
  class Observation;

  /// Observe admission changes without retaining any slot or image storage.
  class Availability final {
  public:
    /// Create an empty observation that cannot wait.
    Availability() noexcept = default;
    /// Block until the captured epoch changes, returning false for cancellation or absent
    /// admission.
    [[nodiscard]] bool Wait(std::stop_token = {}) const;
    /// Advance the observed admission signal without invoking the optional sink.
    void Notify() const noexcept;

  private:
    /// Retain the gate and capture its current epoch before checking availability.
    explicit Availability(std::shared_ptr<Admission>) noexcept;
    /// Keep the wake mechanism alive independently of the pool.
    std::shared_ptr<Admission> admission_;
    /// Epoch against which later wakeups are detected.
    std::uint64_t epoch_ = 0U;
    friend class ImageProductPool;
  };

  /// Committed revision and retained storage capacities measured at selection.
  struct Facts final {
    /// Completed product revision, zero when no selected product is readable.
    std::uint64_t revision = 0U;
    /// Allocated width in pixels, potentially larger than the logical image.
    std::uint32_t capacity_width = 0U;
    /// Allocated height in pixels retained for reuse.
    std::uint32_t capacity_height = 0U;
    /// Pinned transfer staging capacity in bytes.
    std::size_t staging_capacity_bytes = 0U;
  };

  /// Retain a specific completed slot revision against ordinary replacement.
  class Product final {
  public:
    /// Create an empty product without reserving storage.
    Product() noexcept;
    /// Release the retained count and notify potential writers.
    ~Product();
    /// Acquire another counted reference to the same completion.
    Product(const Product&);
    /// Retain the new completion before releasing the old one.
    Product& operator=(const Product&);
    /// Transfer a counted reference without increasing its slot count.
    Product(Product&&) noexcept;
    /// Release the previous completion and take the existing count from the source.
    Product& operator=(Product&&) noexcept;
    /// Verify the retained revision still matches readable storage.
    [[nodiscard]] bool valid() const noexcept;
    /// Return the confirmed completion revision or zero if invalid.
    [[nodiscard]] std::uint64_t revision() const noexcept;
    /// Acquire pixel read leases or return empty for an invalid completion.
    [[nodiscard]] BorrowedImageProductReadView Borrow() const;
    /// Attempt a workspace borrow matching this exact revision, returning empty on contention.
    [[nodiscard]] BorrowedImageWorkspace BorrowWorkspace() const;
    /// Observe display attachment without waiting for a contested admission lock.
    [[nodiscard]] ImageWorkspaceObservation ObserveWorkspace() const;
    /// Capture a weak revision reference without extending retention.
    [[nodiscard]] Observation Observe() const noexcept;

  private:
    /// Adopt a slot whose product count was already incremented under lock.
    Product(std::shared_ptr<Slot>, std::uint64_t) noexcept;
    /// Increment the slot's reader count under the admission mutex.
    void Retain();
    /// Drop this product count before notifying availability observers.
    void Release() noexcept;
    /// Try to lock admission for an exact, unreserved readable revision.
    [[nodiscard]] std::unique_lock<std::mutex> LockWorkspace() const;
    /// Shared physical slot kept alive by this completion handle.
    std::shared_ptr<Slot> slot_;
    /// Revision that must still identify the slot's published pixels.
    std::uint64_t revision_ = 0U;
    friend class ImageProductPool;
    friend class Observation;
  };

  // Remembers an exact completion without keeping its slot occupied. Lock either
  // acquires ordinary product custody before reuse begins, or returns empty.
  /// Remember one completion without preventing its slot from being reused.
  class Observation final {
  public:
    /// Start without a completion to recover.
    Observation() noexcept = default;
    /// Retain the original completion only while readable, unreserved and unchanged.
    [[nodiscard]] Product Lock() const;

    /// Report destruction of the slot independently of possible revision changes.
    [[nodiscard]] bool expired() const noexcept { return slot_.expired(); }

  private:
    /// Capture the product's slot weakly together with its exact revision.
    Observation(const Product& product) noexcept
        : slot_(product.slot_), revision_(product.revision_) {}

    /// Nonowning slot reference allowing reuse while observed.
    std::weak_ptr<Slot> slot_;
    /// Original completion identifier checked during upgrade.
    std::uint64_t revision_{};
    friend class Product;
  };

  // CLEANUP-OFF: Candidate is a move-only reservation with rollback custody; Product is a copyable retained
  // completion handle. Their conventional special-member surface must not be unified behind a false base.
  /// Move-only write reservation retaining any baseline needed before publication.
  class Candidate final {
  public:
    /// Represent an unsuccessful acquisition without holding a slot.
    Candidate() noexcept = default;
    /// Cancel an uncommitted reservation and release associated source and baseline references.
    ~Candidate();
    /// Restrict write access to one reservation owner.
    Candidate(const Candidate&) = delete;
    /// Prevent duplicate cancellation responsibility for the same slot.
    Candidate& operator=(const Candidate&) = delete;
    /// Transfer exclusive admission, source, baseline and publication state.
    Candidate(Candidate&&) noexcept;
    /// Release any abandoned reservation before taking the incoming candidate.
    Candidate& operator=(Candidate&&) noexcept;
    /// Test whether a slot is currently reserved by this candidate.
    [[nodiscard]] bool valid() const noexcept;
    /// Return the submitted revision, zero before publication or after consumption.
    [[nodiscard]] std::uint64_t revision() const noexcept;
    /// Inspect both plane allocations, returning empty identities without a reservation.
    [[nodiscard]] std::array<ImageAllocation, 2U> allocations() const;
    /// Borrow the previously remembered transparent overlay if available.
    [[nodiscard]] ImagePlaneView transparent_semantic() const noexcept;
    /// Validate the completed candidate's exact semantic allocation before marking it transparent.
    void RememberTransparentSemantic(ImagePlaneView);
    /// Check for unfinished pixel edits or workspace finalization.
    [[nodiscard]] bool pending() const;
    /// Return any recorded edit refusal without throwing.
    [[nodiscard]] std::exception_ptr refusal() const noexcept;
    /// Attach one valid retained source before assigning a revision.
    void BindSource(ImageSourceBinding);
    /// Install a read observer on the source awaiting publication.
    void ObserveRelease(ImageReadObserver) noexcept;
    /// Inspect the reserved buffer's workspace or return an empty observation.
    [[nodiscard]] ImageWorkspaceObservation ObserveWorkspace() const;

  private:
    /// Adopt an already reserved slot, optional baseline and preservation policy.
    Candidate(std::shared_ptr<Slot>, Product, ImagePlanePreservation) noexcept;
    /// Cancel workspace writes and retire applicable edits before making the slot available.
    void Release() noexcept;
    /// Exclusive slot claim retained until commit or cancellation.
    std::shared_ptr<Slot> slot_;
    /// Exact completed image carried into publication for preservation.
    Product baseline_;
    /// Retained pixels and optional layer awaiting transfer into the slot.
    ImageSourceBinding source_;
    /// Identify synchronized retained output whose source can be discarded on abandonment.
    bool settled_{};
    /// Baseline planes to carry forward, all by default.
    ImagePlanePreservation preservation_ = ImagePlanePreservation::All;
    /// Nonzero once the candidate has been submitted successfully.
    std::uint64_t revision_ = 0U;
    friend class ImageProductPool;
  };

  // CLEANUP-ON
  /// Create the requested nonempty set of reusable buffers sharing an admission signal.
  ImageProductPool(DeviceContext, ImageProductLayout, std::size_t,
                   std::shared_ptr<ImageProductRetirement> = {});
  /// Disconnect the availability callback and wake outstanding observers.
  ~ImageProductPool();
  /// Keep each slot set under one admission owner.
  ImageProductPool(const ImageProductPool&) = delete;
  /// Forbid replacing a pool with outstanding products or reservations.
  ImageProductPool& operator=(const ImageProductPool&) = delete;
  /// Wait for writable storage, preferring unselected slots and returning empty on cancellation.
  /// Clean-only preservation requires rewriting semantics.
  [[nodiscard]] Candidate Acquire(std::stop_token = {}, Product baseline = {},
                                  ImagePlanePreservation = ImagePlanePreservation::All);
  // Transfer the baseline only on success. A failed try retains custody without
  // emitting a spurious availability notification from a temporary Product.
  /// Try one reservation pass under the admission mutex. Transfer the baseline only on success.
  [[nodiscard]] Candidate TryAcquire(Product& baseline,
                                     ImagePlanePreservation = ImagePlanePreservation::All);
  /// Preserve a compatible baseline or clear new content, then submit and synchronize before
  /// assigning the revision.
  void Publish(ImageStream&, Candidate&, std::uint32_t, std::uint32_t, std::uint64_t,
               ImageProductBuffer::ProductSubmit);
  // Writes only this candidate's existing storage. The callback receives
  // exact post-growth allocation facts and initializes newly acquired regions.
  /// Write existing storage without clearing and let the callback initialize newly exposed regions.
  /// Optional enqueue mode defers settlement.
  void PublishRetained(ImageStream&, Candidate&, std::uint32_t, std::uint32_t, std::uint64_t,
                       ImageProductBuffer::ProductSubmit,
                       ImageSubmission = ImageSubmission::Complete);
  /// Copy a valid source into a fresh reservation, finalize its workspace and commit the output.
  [[nodiscard]] std::array<ImageCopyPath, 2U> CopyFrom(ImageStream&, BorrowedImageProductReadView,
                                                       std::uint64_t);
  /// Copy the source into a supplied reservation and return both plane routes without committing.
  [[nodiscard]] std::array<ImageCopyPath, 2U> CopyFrom(ImageStream&, Candidate&,
                                                       BorrowedImageProductReadView, std::uint64_t);
  /// Select and retain a submitted local candidate. Reject edit refusal, a pending draw or
  /// quarantine. Other display work can remain pending.
  Product Commit(Candidate&&);
  /// Prepare the selected revision for display, returning false if stale or conflicting attachments
  /// cannot detach.
  [[nodiscard]] bool PrepareDisplay(ImageStream&, std::uint64_t,
                                    const std::shared_ptr<ImageWorkspace>&, ImageWorkspaceFinalize);
  /// Attempt removal from each buffer and stop at the first blocked detachment.
  [[nodiscard]] bool DetachDisplay(ImageStream&, const std::shared_ptr<ImageWorkspace>&);
  // Late admission fills an unpublished display allocation from retained raw
  // pixels; the completed product revision and raw plane addresses stay intact.
  /// Try to borrow the selected workspace without waiting for admission.
  [[nodiscard]] BorrowedImageWorkspace BorrowWorkspace() const;
  /// Finalize requested coverage for this pool's candidate after its raw publication.
  void FinalizeWorkspace(Candidate&, ImageWorkspaceCoverage);
  /// Process available completions and retire unused retained sources. Rethrow combined failures
  /// after visiting every slot.
  void CompleteWorkspaces();
  /// Request retirement of pending edits in every buffer.
  void CancelEdits() noexcept;
  /// Combine physical completion and errors from all workspace settlements.
  [[nodiscard]] ImageStreamSettlement SettleWorkspaces() noexcept;
  /// Drop pool references while transferring delayed cleanup to outstanding readers.
  void ReleaseForRetirement() noexcept;
  /// Select an existing valid completion from this pool and retire other edits.
  void Select(const Product&);
  /// Acquire a counted handle to the readable selection or return empty.
  [[nodiscard]] Product Selected() const;
  /// Capture the gate epoch before checking whether storage can be acquired.
  [[nodiscard]] Availability ObserveAvailability() const noexcept;
  /// Return committed metadata for the readable selection or zero-initialized facts.
  [[nodiscard]] Facts SelectedFacts() const;
  /// Sum device, staging and history byte accounting across all retained slots.
  [[nodiscard]] ImageStorageFootprint StorageFootprint() const noexcept;
  /// Borrow selected image planes without exposing an in-progress replacement.
  [[nodiscard]] BorrowedImageProductReadView Borrow() const;
  /// Observe the currently readable selection's workspace or return empty.
  [[nodiscard]] ImageWorkspaceObservation ObserveWorkspace() const;
  /// Install a wake-only function that may execute on a GPU callback thread.
  void SetAvailabilitySink(std::function<void()>);
  /// Count physical slot owners currently held by the pool.
  [[nodiscard]] std::size_t size() const noexcept;

private:
  /// Require an unpublished local reservation and a nonzero proposed revision.
  void ValidateCandidate(const Candidate&, std::uint64_t revision, const char* message) const;
  /// Invalidate previous content and record the revision after copying validated source planes.
  [[nodiscard]] std::array<ImageCopyPath, 2U> CopyValidated(ImageStream&, Candidate&,
                                                            BorrowedImageProductReadView,
                                                            std::uint64_t revision);
  /// Require nonzero pixel dimensions and a submitter, clearing remembered transparency before
  /// writing.
  [[nodiscard]] Slot& PreparePublication(Candidate&, std::uint32_t width, std::uint32_t height,
                                         const ImageProductBuffer::ProductSubmit&);
  /// Complete prior display work and verify the configured workspace contains the requested
  /// product.
  [[nodiscard]] bool PrepareWorkspace(const Product&, std::shared_ptr<ImageWorkspace>,
                                      ImageWorkspaceFinalize);
  /// Reject a supplied baseline from a different pool.
  void ValidateBaseline(const Product&) const;
  /// Require a nonzero revision and a readable source outside this pool with every required plane.
  void ValidateCopySource(const BorrowedImageProductReadView&, std::uint64_t) const;
  /// Gate shared by slots, retained handles and notification observers.
  std::shared_ptr<Admission> admission_;
  /// Fixed reusable buffer set until explicit retirement releases pool ownership.
  std::vector<std::shared_ptr<Slot>> slots_;
};
}  // namespace mmltk::frameworks::gpu
