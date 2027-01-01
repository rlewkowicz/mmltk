#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include "frameworks/gpu/image/image_product_pool.h"
#include "frameworks/gpu/image/image_buffer.h"
#include "system_image_model.h"
#include "product_revision_sequence.h"
#include "frameworks/gpu/cuda/device_execution.h"

namespace mmltk::frameworks::gpu {
/// Select the execution context, image storage and optional model for one runtime.
struct SystemImageRuntimeConfig final {
  /// CUDA ordinal required for a new or adopted context.
  int device = -1;
  /// Copy implementation, defaulting to the CUDA image backend.
  std::shared_ptr<ImageCopyBackend> backend{};
  /// Transfer this optional algorithm owner to the runtime during construction.
  std::unique_ptr<SystemImageModel> model{};
  /// Requested context sharing policy, isolated by default.
  DeviceContextMode context_mode = DeviceContextMode::Isolated;
  /// Input planes to allocate, initially clean image only.
  ImageProductLayout input_layout = ImageProductLayout::Clean;
  /// Output plane composition, defaulting to the clean image alone.
  ImageProductLayout output_layout = ImageProductLayout::Clean;
  /// Number of reusable output slots, one by default.
  std::size_t output_buffer_count = 1U;
  /// Optional display finalizer applied when attaching a shared workspace.
  ImageWorkspaceFinalize workspace_finalize{};
  /// Host memory locality request, negative for automatic selection.
  int numa_node = -1;
  /// Optional resolved placement checked against the selected device and context.
  std::optional<DeviceExecution> execution{};
  /// Shared nonzero revision issuer, independently created by default and required at construction.
  std::shared_ptr<ImageProductRevisionSequence> product_revisions{
    std::make_shared<ImageProductRevisionSequence>()};
  /// Reuse an existing context only if it matches the requested configuration.
  std::optional<DeviceContext> adopted_context{};
};

/// Own the context, model, stream and image pool across publication and retirement.
class SystemImageRuntime final {
private:
  struct RetentionControl;

public:
  /// Retain resources awaiting product release or requiring permanent quarantine.
  class UnsafeCustody final {
  public:
    /// Start without any retained runtime.
    UnsafeCustody() noexcept = default;
    /// Keep the retirement handoff move-only.
    UnsafeCustody(const UnsafeCustody&) = delete;
    /// Prevent copying responsibility for finishing deferred retirement.
    UnsafeCustody& operator=(const UnsafeCustody&) = delete;
    /// Transfer access to the retained resources.
    UnsafeCustody(UnsafeCustody&&) noexcept = default;
    /// Drop the current control reference and take another token's state.
    UnsafeCustody& operator=(UnsafeCustody&&) noexcept = default;
    /// Report whether physical runtime state is still retained.
    [[nodiscard]] bool valid() const noexcept;
    /// Combine recorded runtime and outstanding product failures when available.
    [[nodiscard]] std::exception_ptr failure() const noexcept;
    // Retained raw products and receiver leases may defer retirement. Consume completion
    // on the owner thread; the sink only wakes that owner.
    /// Indicate that later product release may permit ordinary destruction.
    [[nodiscard]] bool deferred() const noexcept;
    /// Retry deferred retirement on the owner thread and report completion separately from failure.
    [[nodiscard]] ImageStreamSettlement FinishRetirement() noexcept;
    /// Install a wake-only callback for changes in product retirement.
    void SetRetirementSink(std::shared_ptr<const std::function<void()>>) noexcept;

  private:
    /// Retain the runtime's prepared control block without allocating another.
    explicit UnsafeCustody(std::shared_ptr<RetentionControl>) noexcept;
    /// Shared state keeping retirement observations and physical resources together.
    std::shared_ptr<RetentionControl> control_;
    friend class SystemImageRuntime;
  };

  /// Report whether teardown is safe and hand off any remaining runtime ownership.
  struct Retirement final {
    // False carries either terminal custody or a healthy deferred token.
    // Keep a deferred token until FinishRetirement reports its final result.
    /// False requires preserving the accompanying deferred or terminal custody.
    bool safe_to_destroy = false;
    /// Error observed during retirement, independent of destruction safety.
    std::exception_ptr failure{};
    /// Move-only token to retain until deferred retirement completes or becomes terminal.
    UnsafeCustody custody{};
  };

  /// Consume the configuration and initialize resources, preserving unsafe partial construction in
  /// the thrown exception.
  explicit SystemImageRuntime(SystemImageRuntimeConfig);
  /// Attempt checked retirement and retain resources that cannot safely be destroyed.
  ~SystemImageRuntime() noexcept;
  /// Keep physical stream and model ownership unique.
  SystemImageRuntime(const SystemImageRuntime&) = delete;
  /// Prevent assignment from bypassing checked retirement.
  SystemImageRuntime& operator=(const SystemImageRuntime&) = delete;
  /// Keep the runtime stable while dependent objects refer to it.
  SystemImageRuntime(SystemImageRuntime&&) = delete;
  /// Disallow replacing a runtime that may have external readers.
  SystemImageRuntime& operator=(SystemImageRuntime&&) = delete;
  /// Return the active device ordinal or minus one after retirement.
  [[nodiscard]] int device() const noexcept;
  /// Borrow the retained context's resolved placement when available.
  [[nodiscard]] const DeviceExecution* execution() const noexcept;
  /// Check whether an active runtime shares the supplied CUDA context.
  [[nodiscard]] bool SharesCudaContext(const DeviceContext&) const noexcept;
  /// Test exact identity of the active runtime context.
  [[nodiscard]] bool UsesContext(const DeviceContext&) const noexcept;
  /// Bind the runtime context to the calling thread, throwing after retirement.
  void BindContext();
  /// Begin an operation by binding this runtime's active context.
  void BeginWork();
  // A known unproved execution boundary retains exact state without issuing
  // further GPU commands. Omission performs ordinary checked settlement.
  /// Settle work and retire resources, or retain them without issuing further GPU commands when
  /// execution is unproved.
  [[nodiscard]] Retirement Retire(std::exception_ptr unproved_execution = {}) noexcept;
  /// Extract remaining custody once from a matching construction failure, including nested image
  /// failures.
  [[nodiscard]] static std::optional<UnsafeCustody> UnsafeConstruction(std::exception_ptr) noexcept;
  /// Exclusive reservation for preparing an output before selection.
  using OutputCandidate = ImageProductPool::Candidate;
  /// Retained reference to a committed output revision.
  using CompletedOutput = ImageProductPool::Product;
  /// Return the selected product or an empty reference if none is available.
  [[nodiscard]] CompletedOutput Completed() const;
  /// Capture an availability observation before attempting a reservation to avoid missed wakeups.
  [[nodiscard]] ImageProductPool::Availability ObserveOutputAvailability() const;
  /// Read the selected revision and capacity information without borrowing pixels.
  [[nodiscard]] ImageProductPool::Facts OutputFacts() const;
  /// Report the output pool's retained storage across slots.
  [[nodiscard]] ImageStorageFootprint OutputStorageFootprint() const;
  /// Wait for a writable output, optionally preserving baseline planes, returning empty on
  /// cancellation.
  [[nodiscard]] OutputCandidate AcquireOutput(std::stop_token = {}, CompletedOutput baseline = {},
                                              ImagePlanePreservation = ImagePlanePreservation::All);
  /// Attempt immediate reservation, consuming the baseline only on success.
  [[nodiscard]] OutputCandidate TryAcquireOutput(
      CompletedOutput& baseline, ImagePlanePreservation = ImagePlanePreservation::All);
  /// Submit and synchronize candidate pixels under a new revision without selecting it.
  void Publish(OutputCandidate&, std::uint32_t, std::uint32_t, ImageProductBuffer::ProductSubmit);
  /// Submit retained content without clearing, optionally deferring synchronization to the caller.
  void PublishRetained(OutputCandidate&, std::uint32_t, std::uint32_t,
                       ImageProductBuffer::ProductSubmit,
                       ImageSubmission = ImageSubmission::Complete);
  // Wake on successful or failed GPU completion. CompleteWork consumes
  // terminal status and establishes physical settlement on the owner.
  /// Register one wake-only callback for successful or failed execution. Call CompleteWork on the
  /// owner thread to collect the result.
  void NotifyWorkCompletion(std::function<void()>);
  /// Synchronize the submission stream and surface deferred execution errors.
  void CompleteWork();
  /// Finalize default workspace coverage and select the completed candidate.
  CompletedOutput CommitOutput(OutputCandidate&&);
  /// Select an already finalized candidate, rejecting outstanding edits or failed resources.
  CompletedOutput CommitFinalizedOutput(OutputCandidate&&);
  /// Apply workspace finalization for the candidate's requested coverage.
  void FinalizeWorkspace(OutputCandidate&, ImageWorkspaceCoverage = {});
  /// Process ready workspace completions and deferred source releases, rethrowing accumulated
  /// failures.
  void CompleteWorkspaces();
  /// Throw for a missing, unadmitted or retired workspace. Return false for stale selection,
  /// contention or pending finalization.
  [[nodiscard]] bool PrepareDisplay(std::uint64_t revision, const std::shared_ptr<ImageWorkspace>&);
  /// Detach the supplied workspace from all output slots, reporting blocked removal.
  [[nodiscard]] bool DetachDisplay(const std::shared_ptr<ImageWorkspace>&);
  /// Borrow the selected output's associated display workspace.
  [[nodiscard]] BorrowedImageWorkspace BorrowWorkspace() const;
  /// Inspect the selected workspace and its state without acquiring a display lease.
  [[nodiscard]] ImageWorkspaceObservation ObserveWorkspace() const;
  /// Reselect a completed product belonging to this output pool.
  void SelectOutput(const CompletedOutput&);
  /// Register a wake-only notification for newly available output storage.
  void SetOutputAvailableSink(std::function<void()>);
  /// Acquire a read view of the current input planes.
  [[nodiscard]] BorrowedImageProductReadView BorrowInput() const;
  /// Publish input pixels, wait for execution and settle outstanding work before propagating a
  /// failure.
  void PublishInput(std::uint32_t, std::uint32_t, ImageProductBuffer::ProductSubmit);
  /// Acquire a read view of the selected output product.
  [[nodiscard]] BorrowedImageProductReadView Borrow() const;
  /// Borrow the active model or return null if absent or retired.
  [[nodiscard]] SystemImageModel* model() noexcept;
  /// Copy into a newly acquired output and commit it, returning each plane's transfer path.
  [[nodiscard]] std::array<ImageCopyPath, 2U> CopyFrom(BorrowedImageProductReadView);
  /// Copy into an existing reservation and report transfer paths without committing.
  [[nodiscard]] std::array<ImageCopyPath, 2U> CopyFrom(OutputCandidate&,
                                                       BorrowedImageProductReadView);
  /// Transfer source planes into input with optional missing-plane initialization and clean-plane
  /// preservation.
  [[nodiscard]] std::array<ImageCopyPath, 2U> CopyInputFrom(
      BorrowedImageProductReadView, ImageProductBuffer::MissingPlaneSubmit = {},
      bool preserve_clean = false);
  /// Acquire, submit and commit a new output revision in one operation.
  void Publish(std::uint32_t width, std::uint32_t height, ImageProductBuffer::ProductSubmit);

private:
  struct State;
  /// Prepare retirement tracking and terminal storage before acquiring physical resources.
  [[nodiscard]] static std::shared_ptr<RetentionControl> ReserveRetention();
  /// Transfer runtime state into existing custody with its failure and deferred status.
  [[nodiscard]] UnsafeCustody Retain(std::exception_ptr, bool deferred = false) noexcept;
  /// Require live mutable runtime state, throwing once retired or retained.
  [[nodiscard]] State& ActiveState();
  /// Require live runtime state for observation, rejecting access after retirement.
  [[nodiscard]] const State& ActiveState() const;
  /// Issue the next output revision from the configured shared sequence.
  [[nodiscard]] std::uint64_t TakeProductRevision();
  /// Current physical resources until destruction or transfer into custody.
  std::shared_ptr<State> state_;
  /// Preallocated control block for delayed and unsafe retirement.
  std::shared_ptr<RetentionControl> retention_;
  /// Retained revision sequence shared by publishers requiring a common ordering.
  const std::shared_ptr<ImageProductRevisionSequence> product_revision_sequence_;
};
}  // namespace mmltk::frameworks::gpu
