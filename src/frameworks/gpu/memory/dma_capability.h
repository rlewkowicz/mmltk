#pragma once
#include <functional>
#include <stop_token>
#include <cstdint>
#include <optional>
#include <memory>
#include <string>
#include "src/frameworks/gpu/memory/dma_backing.h"
#include "src/frameworks/reflection/reflected_declarations.h"
namespace mmltk::frameworks::gpu {
enum class DmaRoute : std::uint8_t { Memory, File, RawRegion, Usb, Desktop, PeerWrite };
enum class DmaState : std::uint8_t { Unavailable, Installed, CheckPending, Refused, Qualified, Revoked };
MMLTK_REFLECT_ENUM(DmaRoute)
MMLTK_REFLECT_ENUM(DmaState)

// Every environment-dependent field participates in equality. Only fields applicable
// to the selected route can contribute proof for that route.
struct DmaIdentity final {
 DmaRoute route{};
 MMLTK_MAX_BYTES(64U) std::string package;
 MMLTK_MAX_BYTES(64U) std::string application;
 MMLTK_MAX_BYTES(64U) std::string runtime;
 MMLTK_MAX_BYTES(64U) std::string trial;
 MMLTK_MAX_BYTES(64U) std::string boot;
 MMLTK_MAX_BYTES(64U) std::string gpu_uuid;
 MMLTK_MAX_BYTES(32U) std::string pci;
 MMLTK_MAX_BYTES(256U) std::string producer;
 MMLTK_MAX_BYTES(128U) std::string filesystem;
 MMLTK_MAX_BYTES(128U) std::string mount;
 MMLTK_MAX_BYTES(128U) std::string object;
 std::uint64_t generation{};
 MMLTK_MAX_BYTES(256U) std::string negotiated_format;
 MMLTK_MAX_BYTES(256U) std::string topology;
 MMLTK_MAX_BYTES(256U) std::string consumers;
 MMLTK_MAX_BYTES(128U) std::string graphics_session;
 bool unlock{};
 bool operator==(const DmaIdentity&) const = default;
};
MMLTK_REFLECT_FIELDS(DmaIdentity)
struct DmaCapability final {
 DmaIdentity identity;
 DmaState state = DmaState::Unavailable;
 std::uint32_t slot_count = kDmaSlots;
 std::uint32_t slot_bytes = kDmaSlotBytes;
 std::uint64_t resident_bytes{};
 MMLTK_MAX_BYTES(512U) std::string reason;
 bool operator==(const DmaCapability&) const = default;
};
MMLTK_REFLECT_FIELDS(DmaCapability)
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
namespace detail { class DmaReceiptWatch; }
struct CaptureGraphics final {
 std::string identity;
 std::stop_token withdrawn;
};
class CaptureDmaProof final {
public:
 CaptureDmaProof(DmaRoute, CaptureGraphics, int exporter);
 void Observe(std::function<void()>);
 [[nodiscard]] const std::string& graphics() const noexcept;
 [[nodiscard]] bool current() const noexcept;
private:
 struct State;
 std::shared_ptr<State> state_;
};
// Only a trusted, route-specific receipt may nominate a negotiated mode.
// Selection is provisional until the producer independently supplies its actual mode.
[[nodiscard]] DmaAdmission inspect_capture_dma(DmaCapability live, DmaRoute route, std::string graphics,
 std::string consumers, std::string negotiated, bool strict, bool active);
// Authenticate the live producer separately from the four exporter modules.
[[nodiscard]] std::string verified_dma_producer(DmaRoute route);
// Reject PRIME imports that do not resolve to a native NVKMS allocation on the consuming GPU.
void require_local_dma_buffer(const std::string& pci,int descriptor);
[[nodiscard]] DmaCapability inspect_dma_exporter(int device);
// Run the selected publication CHECK in isolation before importing a foreign mapping.
void qualify_peer_publication(int source, int destination);
}  // namespace mmltk::frameworks::gpu
