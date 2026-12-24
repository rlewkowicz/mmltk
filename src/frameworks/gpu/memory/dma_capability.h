#pragma once
#include <atomic>
#include <chrono>
#include "src/common/io/scoped_fd.h"
#include "src/common/io/file_digest.h"
#include <functional>
#include <stop_token>
#include <cstdint>
#include <optional>
#include <memory>
#include <string>
#include <string_view>
#include "src/frameworks/gpu/memory/dma_facts.h"
#include "src/frameworks/reflection/reflected_declarations.h"
namespace mmltk::frameworks::gpu {
struct DmaEvidence final {
 DmaIdentity identity;
 bool installed{};
 bool fixture_only{};
 bool physical_transfer{};
 bool visible{};
 bool final_release{};
 bool exact_result{};
 bool all_consumers{};
 bool explicit_raw_authority{};
 bool unlock_boot_verified{};
};
MMLTK_REFLECT_FIELDS(DmaEvidence)
struct DmaAdmission final {
 DmaCapability capability;
 bool admitted{};
 bool legacy_permitted{};
};
MMLTK_REFLECT_FIELDS(DmaAdmission)
// The producer re-reads its live endpoints at admission and on invalidation.
// A lost admission never returns a pre-start legacy decision.
[[nodiscard]] DmaAdmission evaluate_dma(DmaCapability live, const std::optional<DmaEvidence>& verified, bool strict, bool active);
namespace detail {
class DmaReceiptWatch;
}
struct CaptureGraphics final {
 std::string identity;
 std::stop_token withdrawn;
};
// Read-only identity of one committed helper publication. It neither
// constructs a producer nor establishes the actual negotiated mode.
struct CaptureReceipt final {
 DmaEvidence evidence;
 std::string nonce{};
 common::io::FileSnapshot publication{}, boot{};
 [[nodiscard]] bool current(const CaptureGraphics&) const noexcept;
 [[nodiscard]] bool matches_exporter(const DmaCapability&) const;
};
[[nodiscard]] CaptureReceipt committed_capture(DmaRoute);
class CaptureDmaProof final {
public:
 CaptureDmaProof(CaptureGraphics, int exporter);
 void Observe(std::function<void()>);
 [[nodiscard]] const std::string& graphics() const noexcept;
 [[nodiscard]] bool current() const noexcept;

private:
 struct State;
 std::shared_ptr<State> state_;
};
class DeviceDmaPool;
class CaptureRead;
struct CaptureProduct final {
 std::uint64_t session{}, generation{}, ordinal{}, model{}, revision{};
 bool operator==(const CaptureProduct&) const = default;
};
// One explicitly armed physical run. The binding retains only its selected
// checkout, independent of optional diagnostic observers and the browser.
class CaptureQualification final : public std::enable_shared_from_this<CaptureQualification> {
public:
 explicit CaptureQualification(CaptureGraphics);
 void begin(DeviceDmaPool&, DmaCapability, DmaRoute, std::string consumers);
 void bind(std::string negotiated);
 [[nodiscard]] std::shared_ptr<CaptureRead> select(DeviceDmaPool*, CaptureProduct);
 void retire(std::uint64_t session, bool clean) noexcept;
 void finish(bool clean) noexcept;
 void await_stop(std::stop_token, std::chrono::milliseconds timeout);
 [[nodiscard]] DmaEvidence result(const std::string& session) const;
 [[nodiscard]] bool current() const noexcept;

private:
 friend class CaptureRead;
 CaptureGraphics graphics_;
 DeviceDmaPool* pool_{};
 std::optional<CaptureDmaProof> proof_;
 DmaIdentity identity_;
 void signal() noexcept;
 common::io::ScopedFd signal_;
 std::atomic<DeviceDmaPool*> selected_pool_{};
 std::atomic<std::uint64_t> outstanding_{}, released_{}, retired_{};
 std::atomic<int> finished_{};
};
class CaptureRead final {
 friend std::shared_ptr<CaptureRead> CaptureQualification::select(DeviceDmaPool*, CaptureProduct);
 struct Selection {
  explicit Selection() = default;
 };

public:
 CaptureRead(Selection, CaptureProduct product) noexcept : product_(product) {}
 ~CaptureRead();
 void committed(CaptureProduct) noexcept;
 void released(std::uint64_t revision, bool success) noexcept;

private:
 std::shared_ptr<CaptureQualification> run_;
 const CaptureProduct product_;
 std::atomic<bool> committed_{};
};
// Check the current device before negotiating a mode.
// Selection is provisional until the producer independently supplies its actual mode.
[[nodiscard]] DmaAdmission inspect_capture_dma(DmaCapability live, DmaRoute route, std::string graphics, std::string consumers, std::string negotiated, bool strict, bool active);
inline constexpr char dma_exporter_version[] = "/sys/module/nvidia_drm/version";
[[nodiscard]] std::string live_dma_producer(DmaRoute route);
// Reject PRIME imports that do not resolve to a native NVKMS allocation on the consuming GPU.
void require_local_dma_buffer(const std::string& pci, int descriptor);
// Export the verified local allocation, or an already qualified foreign write
// mapping, for another device API. The returned RM handle owns its reference.
[[nodiscard]] common::io::ScopedFd export_dma_memory(const std::string& pci, int descriptor, bool foreign_write);
[[nodiscard]] DmaCapability inspect_dma_exporter(int device);
[[nodiscard]] std::string_view dma_package_selection() noexcept;
// Run the selected publication CHECK in isolation before importing a foreign mapping.
void qualify_peer_publication(int source, int destination);
}  // namespace mmltk::frameworks::gpu
