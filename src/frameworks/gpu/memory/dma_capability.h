#pragma once
#include <atomic>
#include <chrono>
#include "common/io/scoped_fd.h"
#include "common/io/file_digest.h"
#include <functional>
#include <stop_token>
#include <cstdint>
#include <optional>
#include <memory>
#include <string>
#include <string_view>
#include "dma_facts.h"
#include "frameworks/reflection/reflected_declarations.h"

namespace mmltk::frameworks::gpu {
/// Records the physical observations and authority used to qualify a specific DMA route.
struct DmaEvidence final {
  /// Fixes the exact environment and route to which the observations apply.
  DmaIdentity identity;
  /// Confirms that the selected route was installed during verification.
  bool installed{};
  /// Disqualifies evidence collected solely through a synthetic fixture.
  bool fixture_only{};
  /// Confirms real payload transfer through the selected route.
  bool physical_transfer{};
  /// Confirms the transferred result became visible to its destination.
  bool visible{};
  /// Records completion of the last physical release.
  bool final_release{};
  /// Confirms that the observed product matched the expected result.
  bool exact_result{};
  /// Requires verification to include the declared consumer set.
  bool all_consumers{};
  /// Records explicit authorization for the target of a raw-region transfer.
  bool explicit_raw_authority{};
  /// Confirms the boot setting corresponding to the route's unlock requirement.
  bool unlock_boot_verified{};
};
MMLTK_REFLECT_FIELDS(DmaEvidence)

/// Returns the updated route assessment and the permitted execution choices.
struct DmaAdmission final {
  /// Carries the evaluated identity, capacity, state and reason.
  DmaCapability capability;
  /// Indicates whether this check permits the requested DMA path.
  bool admitted{};
  /// Allows a pre-start fallback only when policy and activity permit it.
  bool legacy_permitted{};
};
MMLTK_REFLECT_FIELDS(DmaAdmission)
/// Requires exact live evidence and capacity, allowing fallback only before startup when strict
/// mode is off.
[[nodiscard]] DmaAdmission evaluate_dma(DmaCapability live,
                                        const std::optional<DmaEvidence>& verified, bool strict,
                                        bool active);

namespace detail {
class DmaReceiptWatch;
}

/// Pairs a presentation session with its revocation lifetime.
struct CaptureGraphics final {
  /// Nonempty session identity bound into capture evidence.
  std::string identity;
  /// Requests invalidation when the presentation session ends.
  std::stop_token withdrawn;
};

/// Snapshots one committed capture confirmation and its corresponding boot record.
struct CaptureReceipt final {
  /// Validated physical observations for the selected capture route.
  DmaEvidence evidence;
  /// Helper-issued 36-character identifier for this confirmation.
  std::string nonce{};
  /// Tracks the capture receipt file generation read during validation.
  common::io::FileSnapshot publication{};
  /// Tracks the verified boot file generation underlying the capture confirmation.
  common::io::FileSnapshot boot{};
  /// Checks the live graphics session and both unchanged records with no pending confirmation.
  [[nodiscard]] bool current(const CaptureGraphics&) const noexcept;
  /// Compare the live exporter with the recorded capture facts, substituting the recorded USB
  /// producer for USB routes.
  [[nodiscard]] bool matches_exporter(const DmaCapability&) const;
};

/// Loads a confirmed USB or desktop receipt and rejects incomplete, pending or mismatched boot
/// evidence.
[[nodiscard]] CaptureReceipt committed_capture(DmaRoute);

/// Monitors an admitted capture's exporter and graphics withdrawal signals.
class CaptureDmaProof final {
public:
  /// Borrows the exporter descriptor and requires a graphics token capable of withdrawal.
  CaptureDmaProof(CaptureGraphics, int exporter);
  /// Start a watcher for admission loss. Supply a nonthrowing callback and keep the borrowed
  /// descriptor open until the watcher stops.
  void Observe(std::function<void()>);
  /// Borrows the presentation session identifier retained by the proof.
  [[nodiscard]] const std::string& graphics() const noexcept;
  /// Reports whether both graphics and exporter observations remain current.
  [[nodiscard]] bool current() const noexcept;

private:
  struct State;
  /// Shares observation resources and watcher lifetime across proof copies.
  std::shared_ptr<State> state_;
};
class DeviceDmaPool;
class CaptureRead;

/// Identifies the exact analyzed capture chosen for physical presentation verification.
struct CaptureProduct final {
  /// Capture session that must also report clean retirement.
  std::uint64_t session{};
  /// Live source generation associated with the selected frame.
  std::uint64_t generation{};
  /// Arrival ordinal identifying this frame within its capture session.
  std::uint64_t ordinal{};
  /// Model generation used to analyze the selected frame.
  std::uint64_t model{};
  /// Pixel publication generation expected at physical read release.
  std::uint64_t revision{};
  /// Requires every session, frame, model and pixel identifier to coincide.
  bool operator==(const CaptureProduct&) const = default;
};

/// Tracks one physical capture from exporter admission through presentation and clean retirement.
class CaptureQualification final : public std::enable_shared_from_this<CaptureQualification> {
public:
  /// Requires an active identifiable graphics session and creates the settlement wake event.
  explicit CaptureQualification(CaptureGraphics);
  /// Binds the run once to a verified source pool, route and consumer identity.
  void begin(DeviceDmaPool&, DmaCapability, DmaRoute, std::string consumers);
  /// Records the actual negotiated mode, rejecting changes or lengths outside one to 256 bytes.
  void bind(std::string negotiated);
  /// From a shared qualification owner, claim one fully identified candidate or return empty when
  /// ineligible or busy.
  [[nodiscard]] std::shared_ptr<CaptureRead> select(DeviceDmaPool*, CaptureProduct);
  /// Records clean retirement of a nonzero capture session and fails the run otherwise.
  void retire(std::uint64_t session, bool clean) noexcept;
  /// Signals shutdown status and never overwrites a previously recorded failure with success.
  void finish(bool clean) noexcept;
  /// Waits for matching release and retirement within the timeout, allowing at most thirty seconds
  /// after finish.
  void await_stop(std::stop_token, std::chrono::milliseconds timeout);
  /// Revalidates the live route and returns evidence only for a matching fully settled session.
  [[nodiscard]] DmaEvidence result(const std::string& session) const;
  /// Checks graphics lifetime and absence of a recorded run failure.
  [[nodiscard]] bool current() const noexcept;

private:
  friend class CaptureRead;
  /// Binds all observations to the original presentation lifetime.
  CaptureGraphics graphics_;
  /// Borrows the source pool from admission through final capability recheck.
  DeviceDmaPool* pool_{};
  /// Combines graphics withdrawal and exporter revocation after admission.
  std::optional<CaptureDmaProof> proof_;
  /// Accumulates the exporter, producer, consumer and negotiated mode used for confirmation.
  DmaIdentity identity_;
  /// Wakes the settlement waiter after a qualification transition.
  void signal() noexcept;
  /// Owns the event descriptor used by release, retirement and cancellation.
  common::io::ScopedFd signal_;
  /// Identifies the pool associated with the winning checkout.
  std::atomic<DeviceDmaPool*> selected_pool_{};
  /// Holds the selected pixel revision or zero when another candidate may compete.
  std::atomic<std::uint64_t> outstanding_{};
  /// Records the capture session whose committed pixels completed a successful physical read.
  std::atomic<std::uint64_t> released_{};
  /// Records the session identifier supplied at clean retirement.
  std::atomic<std::uint64_t> retired_{};
  /// Distinguishes pending, clean shutdown and irrevocable failure.
  std::atomic<int> finished_{};
};

/// Connects one selected capture candidate to its eventual commit and physical release.
class CaptureRead final {
  friend std::shared_ptr<CaptureRead> CaptureQualification::select(DeviceDmaPool*, CaptureProduct);

  /// Restricts creation of checkouts to the qualification owner.
  struct Selection {
    /// Provides the private construction token for a selected product.
    explicit Selection() = default;
  };

public:
  /// Captures the chosen product identity before the run assigns the winning checkout.
  CaptureRead(Selection, CaptureProduct product) noexcept : product_(product) {}

  /// Releases an abandoned candidate or fails a committed run missing physical completion.
  ~CaptureRead();
  /// Confirms the exact selected product and fails qualification on identity mismatch.
  void committed(CaptureProduct) noexcept;
  /// Accepts a successful read of the committed revision and wakes the settlement waiter.
  void released(std::uint64_t revision, bool success) noexcept;

private:
  /// Retains the qualification run only for the winning candidate.
  std::shared_ptr<CaptureQualification> run_;
  /// Immutable identity required at native publication and graphics release.
  const CaptureProduct product_;
  /// Distinguishes an unpublished candidate from a read that must physically complete.
  std::atomic<bool> committed_{};
};

/// Checks capture prerequisites provisionally before the producer establishes its actual negotiated
/// mode.
[[nodiscard]] DmaAdmission inspect_capture_dma(DmaCapability live, DmaRoute route,
                                               std::string graphics, std::string consumers,
                                               std::string negotiated, bool strict, bool active);
/// System file reporting the active NVIDIA DRM exporter version.
inline constexpr char dma_exporter_version[] = "/sys/module/nvidia_drm/version";
/// Identifies the live file, raw-region or USB producer and rejects unsupported routes.
[[nodiscard]] std::string live_dma_producer(DmaRoute route);
/// Verifies that a PRIME descriptor resolves to a native NVKMS object on the specified PCI device.
void require_local_dma_buffer(const std::string& pci, int descriptor);
/// Returns a newly owned opaque memory descriptor for a verified local or foreign write import.
[[nodiscard]] common::io::ScopedFd export_dma_memory(const std::string& pci, int descriptor,
                                                     bool foreign_write);
/// Inspects GPU identity, exporter support, BAR capacity and runtime integrity before physical
/// allocation.
[[nodiscard]] DmaCapability inspect_dma_exporter(int device);
/// Returns the package selection compiled into this application.
[[nodiscard]] std::string_view dma_package_selection() noexcept;
/// Runs the selected publication validator in isolation for the source and destination device
/// ordinals.
void qualify_peer_publication(int source, int destination);
}  // namespace mmltk::frameworks::gpu
