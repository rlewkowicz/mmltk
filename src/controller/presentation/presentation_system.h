#pragma once
#include "src/frameworks/reflection/reflected_declarations.h"
#include <sys/types.h>
#include <cstdint>
#include <cstddef>
#include <functional>
#include <filesystem>
#include <memory>
#include <mutex>
#include <stop_token>
#include <optional>
#include <span>
#include <string>
#include <variant>
#include <vector>
#include "src/controller/contracts/application_boundary.h"
#include "src/controller/contracts/diagnostic_context.h"
#include "src/controller/presentation/visual_system_types.h"
#include "src/controller/presentation/visual_runtime.h"
#include "src/controller/presentation/visual_diagnostics.h"
#include "src/frameworks/gpu/image/image_buffer.h"
#include "src/frameworks/gpu/image/image_workspace.h"
namespace mmltk::controller {
struct VisualSourceReader final {
 PresentationSourceIdentity source{};
 std::function<VisualSourceObservation()> observe{};
 std::function<mmltk::frameworks::gpu::BorrowedImageProductReadView()> borrow{};
 std::function<mmltk::frameworks::gpu::ImageWorkspaceObservation()> observe_workspace{};
 std::function<mmltk::frameworks::gpu::BorrowedImageWorkspace()> borrow_workspace{};
 std::function<void(VisualWorkspaceRequest)> request_workspace{};
 std::function<bool(const VisualSourceObservation&, std::vector<std::byte>&)> image_metadata{};
};
enum class PresentationCapabilityCondition : std::uint8_t {
 Unavailable,
 Admitted,
 Ready,
};
MMLTK_REFLECT_ENUM(PresentationCapabilityCondition)
struct PresentationCapability final {
 std::uint64_t surface_high = 0U;
 std::uint64_t surface_low = 0U;
 VisualExtent extent{};
 std::uint64_t generation = 0U;
 PresentationCapabilityCondition condition = PresentationCapabilityCondition::Unavailable;
 [[nodiscard]] bool valid() const noexcept { return (surface_high != 0U || surface_low != 0U) && extent.valid() && generation != 0U && condition != PresentationCapabilityCondition::Unavailable; }
 bool operator==(const PresentationCapability&) const = default;
};
struct PresentationGraphicsIdentity final {
 std::uint64_t session_high{}, session_low{}, generation{};
 [[nodiscard]] bool valid() const noexcept { return (session_high != 0U || session_low != 0U) && generation != 0U; }
 bool operator==(const PresentationGraphicsIdentity&) const = default;
};
struct PresentationSnapshot final {
 std::uint64_t revision = 0U;
 PresentationSourceIdentity selected{};
 VisualFrame completed{};
 std::uint64_t completed_source_revision = 0U;
 std::uint64_t timeline_ready = 0U;
 std::uint64_t presentation_revision = 0U;
 PresentationCapability capability{};
 PresentationGraphicsIdentity graphics{};
 std::stop_token withdrawn;
};
struct PresentationState final {
 std::uint64_t revision = 0U;
 PresentationSourceIdentity selected{};
 bool operator==(const PresentationState&) const = default;
};
struct PresentationPublication final {
 PresentationCapability capability{};
 std::uint64_t timeline_ready = 0U;
 std::uint64_t presentation_revision = 0U;
 std::uint64_t transfer_sequence = 0U;
 [[nodiscard]] bool valid() const noexcept { return capability.valid() && capability.condition == PresentationCapabilityCondition::Ready && timeline_ready != 0U && presentation_revision != 0U; }
};
struct PresentationSubmittedSource final {
 VisualSourceObservation observation{};
 std::uint64_t selection_generation = 0U;
 [[nodiscard]] bool valid() const noexcept { return observation.valid() && selection_generation != 0U; }
 bool operator==(const PresentationSubmittedSource&) const = default;
};
// One immutable operation projection. An unissued copy carries only capability
// and submission; a physical publication also carries its exact transfer.
struct PresentationDiagnosticRecord final {
 PresentationSubmittedSource submitted{};
 PresentationPublication publication{};
 contracts::DiagnosticLink link{};
};
[[nodiscard]] VisualDiagnosticFact presentation_diagnostic_fact(VisualDiagnosticOperation, const PresentationDiagnosticRecord&, int device, std::uint64_t outcome = 0U) noexcept;
enum class PresentationNativeProgress : std::uint8_t {
 Waiting,
 Superseded,
 Published,
 BindingRetired,
};
struct PresentationNativeOutcome final {
 PresentationNativeProgress progress = PresentationNativeProgress::Waiting;
 PresentationSubmittedSource submitted{};
 PresentationPublication publication{};
 PresentationCapability capability{};
 contracts::DiagnosticLink diagnostic_link{};
};
enum class PresentationShutdownResult : std::uint8_t {
 Stopped,
 BrowserTerminalRequired,
};
class PresentationNativeWriter {
public:
 enum class Retirement : std::uint8_t {
  Released,
  RetainedBrowserRead,
  UnsafeFailure,
  ReleasedWithFailure,
 };
 virtual ~PresentationNativeWriter() = default;
 virtual void Submit(PresentationSubmittedSource, const VisualSourceReader&) = 0;
 virtual void WithdrawDisplay(PresentationSourceIdentity, std::uint64_t withdrawn_product_revision, bool retire_arenas) = 0;
 [[nodiscard]] virtual PresentationNativeOutcome Pump(std::uint64_t current_selection_generation) = 0;
 [[nodiscard]] virtual PresentationGraphicsIdentity graphics() const noexcept = 0;
 [[nodiscard]] virtual int poll_fd() const noexcept = 0;
 [[nodiscard]] virtual int completion_fd() const noexcept = 0;
 [[nodiscard]] virtual bool wants_write() const noexcept = 0;
 virtual void SetExpectedBrowserProcessGroup(pid_t) = 0;
 [[nodiscard]] virtual Retirement BrowserPeerLost() noexcept = 0;
 virtual void TerminalCustodyInstalled() noexcept {}
};
using PresentationNativeWriterFactory = std::function<std::unique_ptr<PresentationNativeWriter>()>;
// Explicit acceptance holds. Physical GPU work and the publisher socket remain
// live while a completion is held or a pending arena awaits its fallback draw.
class PresentationAcceptanceGate final {
public:
 enum class Boundary : std::uint8_t { Completion, Capacity, Supersession };
 struct Receipt final {
  std::uint64_t source_high = 0U;
  std::uint64_t source_low = 0U;
  std::uint64_t transfer = 0U;
  std::uint64_t publication = 0U;
  Boundary boundary = Boundary::Completion;
 };
 void SetWake(std::function<void()>);
 void SetObserver(std::function<void(Receipt)>);
 [[nodiscard]] bool Arm();
 [[nodiscard]] bool Release();
 [[nodiscard]] bool Hold(Receipt);
 void ObserveCapacity();
 void HoldSupersession(std::uint64_t high, std::uint64_t low);
 [[nodiscard]] bool SupersessionHeld();
 [[nodiscard]] bool ReleaseSupersession();
 void Stop() noexcept;

private:
 std::mutex mutex_;
 std::function<void()> wake_;
 std::function<void(Receipt)> observer_;
 bool armed_ = false;
 bool held_ = false;
 bool capacity_seen_ = false;
 bool supersession_held_ = false;
 Receipt receipt_{};
 bool stopped_ = false;
};
struct PresentationNativeConfiguration final {
 std::filesystem::path import_socket;
 std::size_t minimum_allocation_bytes = 0U;
 bool pending_supersession_acceptance = false;
 std::shared_ptr<PresentationAcceptanceGate> completion_acceptance{};
};
[[nodiscard]] PresentationNativeWriterFactory make_native_presentation_writer_factory(VisualDeviceSettings, PresentationNativeConfiguration, VisualDiagnosticSink = {});
struct PresentationCompleted final {
 // CLEANUP-IGNORE: Presentation completion has its own reflected identity and durable state-delivery contract.
 PresentationSnapshot snapshot{};
};  // CLEANUP-IGNORE: Presentation event identities are distinct from Annotation's frame and failure events.
struct PresentationCapabilityChanged final {
 PresentationSnapshot snapshot{};
};
struct[[= contracts::reflection::Event{contracts::reflection::EventDelivery::Critical}]] PresentationFailed final {
 PresentationState snapshot{};
 MMLTK_MAX_BYTES(kVisualFailureByteCapacity) std::string detail;
};
class PresentationSystem final {
public:
 using event_type = std::variant<PresentationCompleted, PresentationCapabilityChanged, PresentationFailed>;
 PresentationSystem(VisualDeviceSettings, PresentationNativeWriterFactory, std::span<const VisualSourceReader>, SystemEventSink<event_type> = {}, VisualDiagnosticSink = {});
 ~PresentationSystem();
 [[= contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] PresentationState Select(PresentationSourceIdentity);
 void SourceChanged(PresentationSourceIdentity) noexcept;
 void SetApplicationPeerConnected(bool) noexcept;
 void SetExpectedBrowserProcessGroup(pid_t);
 [[nodiscard]] bool RestartBrowser() noexcept;
 void BrowserPeerLost() noexcept;
 void CloseAdmission() noexcept;
 [[nodiscard]] PresentationShutdownResult Stop() noexcept;
 [[nodiscard]] PresentationShutdownResult Shutdown() noexcept;
 [[nodiscard]] bool stopped() const noexcept;
 [[nodiscard]] PresentationSnapshot snapshot() const;
 [[= contracts::reflection::Snapshot{64U * 1024U}]] [[nodiscard]] PresentationState selection() const;

private:
 class Impl;
 std::unique_ptr<Impl> impl_;
};
MMLTK_REFLECT_FIELDS(PresentationCapability)
MMLTK_REFLECT_FIELDS(PresentationState)
MMLTK_REFLECT_FIELDS(PresentationFailed)
}  // namespace mmltk::controller
