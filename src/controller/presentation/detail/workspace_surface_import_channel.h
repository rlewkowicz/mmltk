#pragma once
#include <sys/types.h>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include "controller/contracts/diagnostic_context.h"
#include "controller/presentation/abi/workspace_surface_import_abi.h"
#include "common/io/scoped_fd.h"
#include "common/io/file_memory.h"
#include "controller/presentation/workspace_presentation_types.h"
#include "controller/presentation/visual/visual_system_types.h"
#include "controller/presentation/runtime/visual_diagnostics.h"

/// Host side of workspace import, publication and renderer receipt handling.
namespace mmltk::controller::presentation {
namespace detail {
struct WorkspaceFrameSignal;
}
/// Wire definitions shared by the native channel and generated browser bindings.
namespace workspace_surface_import = detail::workspace_surface_import;
/// Project immutable source provenance only inside an enabled diagnostic sink.
[[nodiscard]] contracts::DiagnosticWorkspace workspace_source_diagnostic(
    const workspace_surface_import::Record&) noexcept;

/// Random admission key independent of application generations, leases and revisions.
struct WorkspaceSurfaceImportId {
  /// Most significant half of the opaque key.
  std::uint64_t high = 0U;
  /// Least significant half of the opaque key.
  std::uint64_t low = 0U;

  /// Reject only the all-zero sentinel.
  [[nodiscard]] explicit inline operator bool() const noexcept { return high != 0U || low != 0U; }

  /// Draw a nonzero capability and throw if random input fails.
  [[nodiscard]] static WorkspaceSurfaceImportId generate();
  /// Format a valid capability as 32 hexadecimal digits or return empty.
  [[nodiscard]] std::string to_string() const;
  /// Order the two words lexicographically without implying publication order.
  auto operator<=>(const WorkspaceSurfaceImportId&) const = default;
};

/// Move-only allocation reply owning any handles returned by the shell.
struct WorkspaceSurfaceImportOutcome {
  /// Start with an unsuccessful result and no handles.
  WorkspaceSurfaceImportOutcome() = default;
  /// Prevent multiple owners of returned descriptors.
  WorkspaceSurfaceImportOutcome(const WorkspaceSurfaceImportOutcome&) = delete;
  /// Prohibit replacing descriptors by copying another outcome.
  WorkspaceSurfaceImportOutcome& operator=(const WorkspaceSurfaceImportOutcome&) = delete;
  /// Transfer the reply and its imported handles together.
  WorkspaceSurfaceImportOutcome(WorkspaceSurfaceImportOutcome&&) noexcept = default;
  /// Release existing handles and take ownership of the incoming reply.
  WorkspaceSurfaceImportOutcome& operator=(WorkspaceSurfaceImportOutcome&&) noexcept = default;
  /// Capability matching the original admission request.
  WorkspaceSurfaceImportId id{};
  /// The shell successfully prepared the requested resource.
  bool imported = false;
  /// Shell reason to inspect when admission failed.
  workspace_surface_import::FailureCode failure = workspace_surface_import::FailureCode::Import;
  /// Required Vulkan row pitch in bytes for a layout rejection.
  std::uint64_t required_stride = 0U;
  /// Required allocation bytes for the rejected extent on this device.
  std::uint64_t required_size = 0U;
  /// Ready replies retain the exported memory descriptor while CUDA takes a duplicate on successful
  /// import.
  mmltk::common::io::ScopedFd memory_descriptor;
  /// Ready replies provide this separate handle for CUDA to consume on successful semaphore import.
  mmltk::common::io::ScopedFd timeline_descriptor;
  /// Negotiated wire description returned with the allocation.
  workspace_surface_import::Record layout{};
};

/// Identifies a specific offer even when the logical image is reused.
struct WorkspaceRendererSampleIdentity {
  /// Logical session and sequence of the offered image.
  WorkspaceContentIdentity content{};
  /// Nonzero publication distinguishing redraws of the same content.
  std::uint64_t presentation_revision = 0U;

  /// Require both an identified image and an arena publication.
  [[nodiscard]] inline bool valid() const noexcept {
    return content.valid() && presentation_revision != 0U;
  }

  /// Compare the image identity followed by the publication.
  auto operator<=>(const WorkspaceRendererSampleIdentity&) const = default;
};

/// Binds a physical source read to one renderer sample and transfer.
struct WorkspaceReadIdentity final {
  /// Capability of the producer allocation under read.
  WorkspaceSurfaceImportId id{};
  /// Exact page publication consuming this source.
  WorkspaceRendererSampleIdentity sample{};
  /// One-based transfer associated with the timeline handoff.
  std::uint64_t transfer_sequence = 0U;

  /// Require a nonzero allocation identifier, complete sample key and nonzero transfer number.
  [[nodiscard]] bool valid() const noexcept {
    return id && sample.valid() && transfer_sequence != 0U;
  }

  /// Extract a receipt from the capability, overloaded extent fields, publication and offset
  /// without validation.
  [[nodiscard]] static WorkspaceReadIdentity decode(
      const workspace_surface_import::Record& record) noexcept {
    return {{record.id_high, record.id_low},
            {{record.stride, record.size}, record.presentation_revision},
            record.offset};
  }

  /// Compare the complete read including its transfer number.
  auto operator<=>(const WorkspaceReadIdentity&) const = default;
};

/// Acknowledgement that a withdrawn capability’s resources may leave the ledger.
struct WorkspaceSurfaceRetired {
  /// Admission key released by the shell.
  WorkspaceSurfaceImportId id{};
  /// Native generation associated with the completed admission.
  std::uint64_t generation = 0U;
};
/// Distinguishes accepted withdrawal work from retry requirements and completed release.
enum class WorkspaceSurfaceWithdrawalProgress : std::uint8_t {
  /// The drop entered the outbound queue and awaits retirement.
  Submitted,
  /// The channel holds the drop until outbound space becomes available.
  Retained,
  /// An earlier withdrawal already owns this capability’s release.
  Pending,
  /// The peer has finished releasing this capability.
  Retired,
  /// Retry the withdrawal because no queue slot was available.
  Capacity,
  /// The channel cannot accept this request for the specified key.
  Invalid,
};

/// Result of transferring a physical retirement request to the channel.
struct WorkspaceSurfaceWithdrawal {
  /// Indicates who must advance retirement or retry.
  WorkspaceSurfaceWithdrawalProgress progress = WorkspaceSurfaceWithdrawalProgress::Invalid;
  /// Requested capability, including on failure.
  WorkspaceSurfaceImportId id{};
  /// Admission generation when returned, zero if omitted.
  std::uint64_t generation = 0U;
};

/// Page sample held through final GPU use and correlated with its originating arena. The
/// presentation revision and content identify the renderer sample.
struct WorkspaceRendererPresentation {
  /// Capability mapping this renderer receipt to a native arena.
  WorkspaceSurfaceImportId resource{};
  /// Native lifetime of the admitted destination.
  std::uint64_t generation = 0U;
  /// Workspace plane occupied by the sample.
  WorkspacePresentationLayer layer = WorkspacePresentationLayer::Invalid;
  /// Zero-based mailbox position, initially unset.
  std::uint32_t slot = UINT32_MAX;
  /// Logical image currently occupying this slot.
  WorkspaceContentIdentity content{};
  /// Arena revision disambiguating successive occupants with identical content.
  std::uint64_t presentation_revision = 0U;

  /// Extract the content and publication pair independently of physical location.
  [[nodiscard]] inline WorkspaceRendererSampleIdentity sample() const noexcept {
    return {.content = content, .presentation_revision = presentation_revision};
  }

  /// Compare destination, generation, location and exact sample.
  auto operator<=>(const WorkspaceRendererPresentation&) const = default;
};

/// Own the shared frame mapping and publish before raising its event to avoid an application
/// message per frame. The shell reads the transferred mapping atomically.
class WorkspaceSurfaceFrameSignal {
public:
  /// Start without shared storage or an open descriptor.
  WorkspaceSurfaceFrameSignal() noexcept = default;
  /// Keep ownership of the writable mapping unique.
  WorkspaceSurfaceFrameSignal(const WorkspaceSurfaceFrameSignal&) = delete;
  /// Disallow duplicating mapping ownership by assignment.
  WorkspaceSurfaceFrameSignal& operator=(const WorkspaceSurfaceFrameSignal&) = delete;
  /// Transfer the mapping together with its backing descriptor.
  WorkspaceSurfaceFrameSignal(WorkspaceSurfaceFrameSignal&&) noexcept = default;
  /// Release the old mapping before replacing its descriptor.
  WorkspaceSurfaceFrameSignal& operator=(WorkspaceSurfaceFrameSignal&& other) noexcept;
  /// Allocate and map the shared frame region, throwing on setup failure.
  [[nodiscard]] static WorkspaceSurfaceFrameSignal create();
  /// Borrow the backing descriptor while the signal owns it.
  [[nodiscard]] int descriptor() const noexcept;
  /// Borrow writable publication storage for the mapping lifetime.
  [[nodiscard]] detail::WorkspaceFrameSignal* mapping() const noexcept;

private:
  /// Keeps the shared frame file open while mapped.
  mmltk::common::io::ScopedFd descriptor_;
  /// Owns the mapped header and trailing metadata storage.
  mmltk::common::io::MappedByteRegion region_;
};

/// Bounded native endpoint for Vulkan admission, timeline exchange and exact physical-read
/// receipts.
class WorkspaceSurfaceImportChannel final {
public:
  /// Replace the supplied socket path with an owner-only nonblocking Unix listener or throw on
  /// setup failure.
  explicit WorkspaceSurfaceImportChannel(const std::filesystem::path& socket_path,
                                         VisualDiagnosticSink diagnostics = {});
  /// Discard peer state and unlink the listening socket.
  ~WorkspaceSurfaceImportChannel();
  /// Keep listener and session ownership unique.
  WorkspaceSurfaceImportChannel(const WorkspaceSurfaceImportChannel&) = delete;
  /// Prevent replacing a live endpoint by copying.
  WorkspaceSurfaceImportChannel& operator=(const WorkspaceSurfaceImportChannel&) = delete;
  /// Borrow the channel's socket path, which becomes empty on close.
  [[nodiscard]] const std::filesystem::path& socket_path() const noexcept;
  /// Borrow the connected peer or listener descriptor for polling, returning a negative value after
  /// close.
  [[nodiscard]] int poll_fd() const noexcept;
  /// Check whether an accepted peer can exchange records without terminal failure.
  [[nodiscard]] bool connected() const noexcept;
  /// Return the bound WebGPU generation even before allocation, or zero when unavailable.
  [[nodiscard]] std::uint64_t binding_generation() const noexcept;
  /// Request writable readiness while connected work remains queued.
  [[nodiscard]] bool wants_write() const noexcept;
  /// Require a connected peer and a written admission without withdrawal.
  [[nodiscard]] bool claimable(WorkspaceSurfaceImportId) const noexcept;
  /// Consume a nonterminal peer disconnect once before resetting the session.
  [[nodiscard]] bool consume_peer_loss() noexcept;
  /// Restrict future peers to the specified process group or disable filtering with a negative
  /// value.
  void set_expected_process_group(pid_t process_group);
  /// Discard peer queues and admissions while retaining the listener and any terminal error.
  void reset_peer() noexcept;
  /// Release peer and listener resources and remove the socket path.
  void close() noexcept;
  /// Admit a nonzero capability, generation and pixel extent, retaining the arena route on success.
  /// Setup duplicates the event, frame and access descriptors. Firefox supplies separate memory and
  /// timeline handles after initial Vulkan ownership.
  [[nodiscard]] bool admit_arena(WorkspaceSurfaceImportId, std::uint64_t generation,
                                 std::uint32_t width, std::uint32_t height,
                                 std::uint64_t selection_generation = 0U,
                                 std::uint64_t frame_revision = 0U);
  /// Queue duplicate event, frame and gate handles with a source descriptor exactly when the DMA
  /// epoch is nonzero.
  [[nodiscard]] bool admit_source(workspace_surface_import::Record, std::uint64_t generation,
                                  int frame_edge, int frame_signal, int access_signal,
                                  std::uint64_t selection_generation = 0U,
                                  std::uint64_t frame_revision = 0U, int source = -1);
  /// Acknowledge an exact released read after draining its transitions, returning false on mismatch
  /// or transmission failure.
  [[nodiscard]] bool read_settled(WorkspaceReadIdentity);
  /// Coalesce an inclusive, nonzero source revision cutoff without retiring the destination arena.
  [[nodiscard]] bool withdraw_visible(PresentationSourceIdentity source,
                                      std::uint64_t withdrawn_product_revision);
  /// Request a physical drop and report whether the channel retained it or the caller must retry.
  [[nodiscard]] WorkspaceSurfaceWithdrawal withdraw(WorkspaceSurfaceImportId id);
  /// Accept the expected browser and advance socket work on readiness without blocking.
  void pump();
  /// Pop the oldest allocation reply and transfer its descriptors, or return empty.
  [[nodiscard]] std::optional<WorkspaceSurfaceImportOutcome> take_outcome();
  /// Pop acquisition and release submissions in receive order, or return empty.
  [[nodiscard]] std::optional<workspace_surface_import::Record> take_source_transition();
  /// Consume the pending capacity notification if present.
  [[nodiscard]] std::optional<WorkspaceSurfaceImportId> take_capacity_wake();
  /// Consume the oldest retirement and free its admission slot.
  [[nodiscard]] std::optional<WorkspaceSurfaceRetired> take_retirement();
  /// Copy the first irreversible protocol failure if one occurred.
  [[nodiscard]] std::optional<std::string> terminal_error() const;

private:
  struct Impl;
  /// Owns socket descriptors, protocol state and bounded admission queues.
  std::unique_ptr<Impl> impl_;
};
}  // namespace mmltk::controller::presentation
