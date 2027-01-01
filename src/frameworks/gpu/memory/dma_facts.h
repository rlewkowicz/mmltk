#pragma once
#include <cstdint>
#include <string>
#include "dma_backing.h"
#include "frameworks/reflection/reflected_declarations.h"

namespace mmltk::frameworks::gpu {
/// Selects the physical transfer path whose identity and evidence must be verified.
enum class DmaRoute : std::uint8_t {
  /// Checks the underlying GPU memory exporter independently of a specific producer.
  Memory,
  /// Addresses file-backed input using the selected kernel and filesystem identity.
  File,
  /// Targets a storage region requiring explicit authority over its contents.
  RawRegion,
  /// Qualifies a USB capture producer and its negotiated video mode.
  Usb,
  /// Qualifies desktop capture against the active graphics session.
  Desktop,
  /// Validates publication into another GPU's memory by the sending device.
  PeerWrite
};
/// Reports how far the current route has progressed through admission or revocation.
enum class DmaState : std::uint8_t {
  /// The required transfer path could not be found.
  Unavailable,
  /// The selected components are present without a completed qualification.
  Installed,
  /// The exporter still requires physical validation for the selected route.
  CheckPending,
  /// Admission failed before the requested route could be established.
  Refused,
  /// Complete transfer evidence matches the live route and source capacity.
  Qualified,
  /// Prior or active authorization no longer matches the available evidence.
  Revoked
};
MMLTK_REFLECT_ENUM(DmaRoute)
MMLTK_REFLECT_ENUM(DmaState)

/// Binds evidence to all applicable runtime, device, producer and consumer facts.
struct DmaIdentity final {
  /// Determines which additional identity fields are required for admission.
  DmaRoute route{};
  /// Identifies the enrolled host package associated with verification.
  MMLTK_MAX_BYTES(64U) std::string package {};
  /// Digest of the running application executable.
  MMLTK_MAX_BYTES(64U) std::string application {};
  /// Digest identifying the selected GPU runtime inventory.
  MMLTK_MAX_BYTES(64U) std::string runtime {};
  /// Links verification to the enrolled boot trial.
  MMLTK_MAX_BYTES(64U) std::string trial {};
  /// Identifies the host boot for which evidence was obtained.
  MMLTK_MAX_BYTES(64U) std::string boot {};
  /// Stable UUID of the physical GPU owning the source allocation.
  MMLTK_MAX_BYTES(64U) std::string gpu_uuid {};
  /// PCI bus address used to locate the matching device and render node.
  MMLTK_MAX_BYTES(32U) std::string pci {};
  /// Identifies the active exporter or route-specific producer implementation.
  MMLTK_MAX_BYTES(256U) std::string producer {};
  /// Filesystem identity required for storage-backed routes.
  MMLTK_MAX_BYTES(128U) std::string filesystem {};
  /// Identifies the mount supplying the qualified storage object.
  MMLTK_MAX_BYTES(128U) std::string mount {};
  /// Identifies the selected file or authorized raw target.
  MMLTK_MAX_BYTES(128U) std::string object {};
  /// Nonzero version of the storage object bound to the evidence.
  std::uint64_t generation{};
  /// Actual capture mode that must remain stable after negotiation.
  MMLTK_MAX_BYTES(256U) std::string negotiated_format {};
  /// Identifies the transfer environment, including device addressing and IOMMU placement for
  /// memory export.
  MMLTK_MAX_BYTES(256U) std::string topology {};
  /// Describes the full set of consumers covered by verification.
  MMLTK_MAX_BYTES(256U) std::string consumers {};
  /// Binds capture evidence to one presentation session.
  MMLTK_MAX_BYTES(128U) std::string graphics_session {};
  /// Indicates whether the matching boot must confirm an unlocked configuration.
  bool unlock{};
  /// Compares every environment-dependent fact when deciding whether evidence remains applicable.
  bool operator==(const DmaIdentity&) const = default;
};
MMLTK_REFLECT_FIELDS(DmaIdentity)

/// Summarizes one device route's identity, admission state and available source capacity.
struct DmaCapability final {
  /// Names the environment inspected for this assessment.
  DmaIdentity identity;
  /// Starts unavailable until discovery establishes a more specific outcome.
  DmaState state = DmaState::Unavailable;
  /// Number of source slots expected by the producer.
  std::uint32_t slot_count = kDmaSlots;
  /// Grantable payload capacity in bytes for each slot.
  std::uint32_t slot_bytes = kDmaSlotBytes;
  /// Physical bytes allocated to the source backing, zero before allocation.
  std::uint64_t resident_bytes{};
  /// Diagnostic for unavailability, refusal or loss of qualification, limited to 512 bytes.
  MMLTK_MAX_BYTES(512U) std::string reason {};
  /// Compares complete route assessments including capacity and diagnostics.
  bool operator==(const DmaCapability&) const = default;
};
MMLTK_REFLECT_FIELDS(DmaCapability)
}  // namespace mmltk::frameworks::gpu
