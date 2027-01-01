#pragma once
#include <cstddef>
#include "frameworks/gpu/memory/dma_backing.h"
#include <cstdint>
#include <limits>
#include <type_traits>

/// Frozen native import contract projected into Rust with wire types, values and layout checks for
/// Firefox. Change the ABI version when the layout or an opcode's meaning changes.
namespace mmltk::controller::presentation::detail::workspace_surface_import {
/// Wire version shared by both peers, advanced only when layout or opcode meaning changes.
inline constexpr std::uint32_t kAbiVersion = 20U;
/// Fixed 32-bit operation shared with generated Rust records.
enum class Opcode : std::uint32_t {  // NOLINT(performance-enum-size)
  /// Request an independent Vulkan allocation with event, frame and gate descriptors plus optional
  /// source memory.
  Allocate = 1U,
  /// Withdraw a capability whose outstanding reads or samples must finish before retirement is
  /// acknowledged.
  Drop = 2U,
  /// Return initialized source memory, timeline handles and immutable negotiated layout.
  Ready = 3U,
  /// Report that no texture was produced and identify the cause in the code field.
  Failed = 4U,
  /// Report renewed capacity with the released sample's content, revision and slot encoded as twice
  /// the layer plus the slot plus one. The stride and size fields carry the content identity, and
  /// the presentation revision identifies the arena sample.
  Available = 5U,
  /// Confirm the identified mailbox sample was occupied and offered to the page.
  Presented = 6U,
  /// Confirm release of the exact sample after rejection or final GPU use.
  Completed = 7U,
  /// Confirm all page samples and private resources for the withdrawn capability have been
  /// released.
  Retired = 8U,
  /// Request a reusable two-slot page destination without transferring source memory.
  Arena = 9U,
  /// Confirm arena creation with the negotiated device and layout.
  ArenaReady = 10U,
  /// Report native observation of the matching even timeline point independently of page sample
  /// release.
  ReadSettled = 11U,
  /// Confirm the shell acquired the physical generation gate for this offer.
  Acquired = 12U,
  /// Report final release and even signal submission while retaining the read until settlement.
  ReleaseSubmitted = 13U,
  /// Detach an arena from the device while existing reads settle independently of replacement.
  BindingRetired = 14U,
  /// Withdraw a source session and instance through the last arena, which may be absent before
  /// admission. The stride and code fields identify the session and instance respectively.
  WithdrawVisible = 15U,
  /// Publish the increasing binding generation in the low word with code one for bound or zero for
  /// withdrawal and all extents zero. Keep the high word zero.
  BindingChanged = 16U,
};
/// Fixed 32-bit reason for texture admission failure, leaving recovery to the recipient.
enum class FailureCode : std::uint32_t {  // NOLINT(performance-enum-size)
  /// The shell declined admission of this request.
  NotAdmitted = 1U,
  /// The supplied resource description cannot be used by the shell.
  UnsupportedDescriptor = 2U,
  /// Creating the graphics import failed.
  Import = 3U,
  /// Report required pitch and allocation bytes in stride and size when the requested capacity
  /// cannot fit the image.
  Layout = 4U,
};
/// Linear Vulkan image modifier required for pitched CUDA access.
inline constexpr std::uint64_t kModifierLinear = 0U;
/// Ancillary position of the event descriptor announcing frame publication.
inline constexpr std::size_t kAllocateFrameEdgeDescriptor = 0U;
/// Ancillary position of the shared frame mapping.
inline constexpr std::size_t kAllocateFrameSignalDescriptor = 1U;
/// Ancillary position of the physical generation gate.
inline constexpr std::size_t kAllocateAccessDescriptor = 2U;
/// Required handle count for allocation without a separate source.
inline constexpr std::uint32_t kAllocateDescriptorCount = 3U;
/// Additional handle position for the DMA source backing.
inline constexpr std::size_t kAllocateSourceDescriptor = kAllocateDescriptorCount;
/// Receive capacity needed for the largest valid descriptor inventory.
inline constexpr std::uint32_t kMaximumDescriptorCount = kAllocateSourceDescriptor + 1U;
/// Reply position of the exported Vulkan memory handle.
inline constexpr std::size_t kReadyMemoryDescriptor = 0U;
/// Reply position of the exported timeline semaphore.
inline constexpr std::size_t kReadyTimelineDescriptor = 1U;
/// Required handle count in a successful source allocation reply.
inline constexpr std::uint32_t kReadyDescriptorCount = 2U;

/// Fixed-layout message whose operation determines active fields and ancillary descriptors.
struct Record {
  /// Must match the receiver’s frozen wire version.
  std::uint32_t abi_version = kAbiVersion;
  /// Selects message interpretation and required descriptor count.
  Opcode opcode = Opcode::Allocate;
  /// Upper capability word, zero for binding changes.
  std::uint64_t id_high = 0U;
  /// Lower capability word or increasing peer binding generation.
  std::uint64_t id_low = 0U;
  /// Requested or negotiated image width in pixels.
  std::uint32_t width = 0U;
  /// Requested or negotiated image height in pixels.
  std::uint32_t height = 0U;
  /// Byte pitch for image layout or session identifier for content receipts and visible withdrawal.
  std::uint64_t stride = 0U;
  /// Allocation bytes, or logical sequence for sample and source-read receipts.
  std::uint64_t size = 0U;
  /// Use the linear layout modifier for every operation, including records with no image.
  std::uint64_t modifier = kModifierLinear;
  /// Operation-specific failure, one-based mailbox slot, binding state or withdrawn instance.
  std::uint32_t code = 0U;
  /// Declare the exact canonical ancillary descriptor count and send that many handles.
  std::uint32_t descriptors = 0U;
  /// Exact arena publication matched by mailbox notifications and source-read receipts.
  std::uint64_t presentation_revision = 0U;
  /// Upper word of the arena owning a source allocation.
  std::uint64_t arena_high = 0U;
  /// Lower word of the arena owning a source allocation.
  std::uint64_t arena_low = 0U;
  /// Nonzero physical generation identity exchanged when allocating source memory.
  std::uint64_t allocation_identity = 0U;
  /// Nonzero device lifetime associated with the negotiated layout.
  std::uint64_t device_incarnation = 0U;
  /// Image offset in bytes or exact transfer number for source-read receipts.
  std::uint64_t offset = 0U;
  /// Required power-of-two byte boundary for image memory.
  std::uint64_t alignment = 0U;
  /// Nonzero Vulkan UUID identifying the negotiated physical device.
  std::uint8_t device_uuid[16]{};
  /// One indicates that the image requires its own allocation.
  std::uint32_t dedicated = 0U;
  /// Nonempty mask of compatible Vulkan memory types.
  std::uint32_t memory_type_bits = 0U;
  /// One permits direct producer sampling in GENERAL layout while zero selects the copy route.
  std::uint64_t direct_sampling = 0U;
  /// Inclusive source-product revision cutoff used only during visible withdrawal.
  std::uint64_t withdrawn_product_revision = 0U;
  /// Nonzero DMA backing generation on direct source allocation and readiness, otherwise zero.
  std::uint64_t source_epoch{};
  /// Nonzero filesystem identity of the exported source backing.
  std::uint64_t source_inode{};
  /// Total backing size in bytes, capped at one GiB.
  std::uint64_t source_bytes{};
  /// Usable buffer bytes spanning at least the DMA pool and bounded by the allocation.
  std::uint64_t source_buffer_bytes{};
  /// Power-of-two byte alignment of the shared source.
  std::uint64_t source_alignment{};
  /// Vulkan memory type index below 32.
  std::uint32_t source_memory_type{};
  /// Nonzero usage mask negotiated for the imported buffer.
  std::uint32_t source_usage{};
  /// One requires dedicated allocation of the source buffer.
  std::uint32_t source_dedicated{};
  /// Must match the native DMA backing format when a source is present.
  std::uint32_t source_version{};
  /// Compare every wire field including the device identifier and source description.
  constexpr bool operator==(const Record&) const noexcept = default;
};

static_assert(std::is_standard_layout_v<Record>);
static_assert(std::is_trivially_copyable_v<Record>);
static_assert(alignof(Record) == 8U);
static_assert(sizeof(Record) == 216U);
static_assert(offsetof(Record, abi_version) == 0U);
static_assert(offsetof(Record, opcode) == 4U);
static_assert(offsetof(Record, id_high) == 8U);
static_assert(offsetof(Record, id_low) == 16U);
static_assert(offsetof(Record, width) == 24U);
static_assert(offsetof(Record, height) == 28U);
static_assert(offsetof(Record, stride) == 32U);
static_assert(offsetof(Record, size) == 40U);
static_assert(offsetof(Record, modifier) == 48U);
static_assert(offsetof(Record, code) == 56U);
static_assert(offsetof(Record, descriptors) == 60U);
static_assert(offsetof(Record, presentation_revision) == 64U);
static_assert(kAllocateAccessDescriptor < kAllocateDescriptorCount);
static_assert(kReadyTimelineDescriptor < kReadyDescriptorCount);
static_assert(kReadyMemoryDescriptor != kReadyTimelineDescriptor);

/// Portable layout facts for checking native boundaries without importing foreign declarations.
struct LayoutPacket {
  /// Expected operation and layout revision.
  std::uint32_t abi_version = kAbiVersion;
  /// Wire storage occupied by one message in bytes.
  std::uint32_t record_size = sizeof(Record);
  /// Required byte alignment of a message address.
  std::uint32_t record_alignment = alignof(Record);
  /// Base descriptor inventory before adding optional source memory.
  std::uint32_t allocate_descriptor_count = kAllocateDescriptorCount;
  /// Expected descriptors for a successful allocation reply.
  std::uint32_t ready_descriptor_count = kReadyDescriptorCount;
  /// Largest ancillary handle inventory accepted at the boundary.
  std::uint32_t maximum_descriptor_count = kMaximumDescriptorCount;
  /// Byte displacement to the message discriminator.
  std::uint32_t opcode_offset = offsetof(Record, opcode);
  /// Byte displacement to the first capability word.
  std::uint32_t capability_offset = offsetof(Record, id_high);
  /// Byte displacement to the exact arena publication field.
  std::uint32_t presentation_revision_offset = offsetof(Record, presentation_revision);
};

static_assert(std::is_standard_layout_v<LayoutPacket>);
static_assert(std::is_trivially_copyable_v<LayoutPacket>);

/// Project the compiled native layout for comparison with the peer.
[[nodiscard]] inline constexpr LayoutPacket layout_packet() noexcept {
  return {};
}

/// Require every reported size, alignment, offset, version and descriptor count to match.
[[nodiscard]] inline constexpr bool valid(const LayoutPacket& packet) noexcept {
  const LayoutPacket expected{};
  return packet.maximum_descriptor_count == expected.maximum_descriptor_count &&
         packet.abi_version == expected.abi_version && packet.record_size == expected.record_size &&
         packet.record_alignment == expected.record_alignment &&
         packet.allocate_descriptor_count == expected.allocate_descriptor_count &&
         packet.ready_descriptor_count == expected.ready_descriptor_count &&
         packet.opcode_offset == expected.opcode_offset &&
         packet.capability_offset == expected.capability_offset &&
         packet.presentation_revision_offset == expected.presentation_revision_offset;
}

/// Return the exact ancillary count for this opcode, including optional DMA backing only on
/// allocation. A mismatched descriptor count violates framing at either endpoint.
[[nodiscard]] inline constexpr std::uint32_t descriptor_count(const Opcode opcode,
                                                              bool source = false) noexcept {
  if (opcode == Opcode::Allocate) {
    return source ? kMaximumDescriptorCount : kAllocateDescriptorCount;
  }
  return opcode == Opcode::Ready ? kReadyDescriptorCount : 0U;
}

/// Check version, operation, capability, layout bounds and declared handle inventory before
/// processing external resources.
[[nodiscard]] inline bool valid(const Record& record) noexcept {
  const bool known =
      record.opcode == Opcode::Allocate || record.opcode == Opcode::Drop ||
      record.opcode == Opcode::Ready || record.opcode == Opcode::Failed ||
      record.opcode == Opcode::Available || record.opcode == Opcode::Presented ||
      record.opcode == Opcode::Completed || record.opcode == Opcode::Retired ||
      record.opcode == Opcode::Arena || record.opcode == Opcode::ArenaReady ||
      record.opcode == Opcode::ReadSettled || record.opcode == Opcode::Acquired ||
      record.opcode == Opcode::ReleaseSubmitted || record.opcode == Opcode::BindingRetired ||
      record.opcode == Opcode::WithdrawVisible || record.opcode == Opcode::BindingChanged;
  if (!known || record.abi_version != kAbiVersion || record.modifier != kModifierLinear ||
      record.descriptors != descriptor_count(record.opcode, record.source_epoch != 0) ||
      ((record.id_high == 0U && record.id_low == 0U) && record.opcode != Opcode::WithdrawVisible) ||
      ((record.withdrawn_product_revision != 0U) != (record.opcode == Opcode::WithdrawVisible))) {
    return false;
  }
  if (record.source_epoch) {
    if ((record.opcode != Opcode::Allocate && record.opcode != Opcode::Ready) ||
        !record.direct_sampling || !record.source_inode ||
        record.source_buffer_bytes < frameworks::gpu::kDmaSourceBytes ||
        record.source_buffer_bytes > record.source_bytes || record.source_bytes > (1ULL << 30) ||
        !record.source_alignment || (record.source_alignment & (record.source_alignment - 1)) ||
        record.source_memory_type >= 32 || !record.source_usage || record.source_dedicated > 1 ||
        record.source_version != frameworks::gpu::DmaBacking{}.version)
      return false;
  } else if (record.source_inode || record.source_bytes || record.source_buffer_bytes ||
             record.source_alignment || record.source_memory_type || record.source_usage ||
             record.source_dedicated || record.source_version)
    return false;
  const bool empty_extent =
      record.width == 0U && record.height == 0U && record.stride == 0U && record.size == 0U;
  bool uuid_valid = false;
  for (const auto byte : record.device_uuid)
    uuid_valid = uuid_valid || byte != 0U;
  const bool empty_layout =
      record.arena_high == 0U && record.arena_low == 0U && record.allocation_identity == 0U &&
      record.device_incarnation == 0U &&
      (record.offset == 0U || record.opcode == Opcode::ReadSettled ||
       record.opcode == Opcode::Acquired || record.opcode == Opcode::ReleaseSubmitted) &&
      record.alignment == 0U && !uuid_valid && record.dedicated == 0U &&
      record.memory_type_bits == 0U && record.direct_sampling == 0U;
  if (record.opcode != Opcode::Allocate && record.opcode != Opcode::Ready &&
      record.opcode != Opcode::ArenaReady && !empty_layout)
    return false;
  const bool layout_valid =
      record.width != 0U && record.height != 0U &&
      record.stride >= static_cast<std::uint64_t>(record.width) * 4U &&
      record.offset <= record.size && record.stride != 0U &&
      record.height <= (record.size - record.offset) / record.stride && record.alignment != 0U &&
      (record.alignment & (record.alignment - 1U)) == 0U &&
      record.size <= static_cast<std::uint64_t>(std::numeric_limits<std::ptrdiff_t>::max()) &&
      record.device_incarnation != 0U && uuid_valid && record.dedicated <= 1U &&
      record.memory_type_bits != 0U && record.direct_sampling <= 1U;
  switch (record.opcode) {
    case Opcode::BindingChanged:
      return empty_extent && record.id_high == 0U && record.id_low != 0U && record.code <= 1U &&
             record.presentation_revision == 0U;
    case Opcode::Ready:
    case Opcode::Allocate: {
      return layout_valid && record.allocation_identity != 0U &&
             (record.arena_high != 0U || record.arena_low != 0U) && record.code == 0U &&
             record.modifier == kModifierLinear && record.presentation_revision == 0U;
    }
    case Opcode::Arena:
      return record.width != 0U && record.height != 0U && record.stride == 0U &&
             record.size == 0U && record.code == 0U && record.presentation_revision == 0U;
    case Opcode::ArenaReady:
      return layout_valid && record.arena_high == 0U && record.arena_low == 0U &&
             record.allocation_identity == 0U && record.modifier == kModifierLinear &&
             record.code == 0U && record.presentation_revision == 0U;
    case Opcode::ReadSettled:
    case Opcode::Acquired:
    case Opcode::ReleaseSubmitted:
      return record.offset != 0U && record.width == 0U && record.height == 0U &&
             record.code == 0U && (record.stride != 0U || record.size != 0U) &&
             record.presentation_revision != 0U;
    case Opcode::WithdrawVisible:
      return record.width == 0U && record.height == 0U && record.size == 0U && record.code != 0U &&
             record.stride != 0U && record.presentation_revision == 0U;
    case Opcode::Drop:
    case Opcode::Retired:
    case Opcode::BindingRetired:
      return empty_extent && record.modifier == kModifierLinear && record.code == 0U &&
             record.presentation_revision == 0U;
    case Opcode::Available:
    case Opcode::Presented:
    case Opcode::Completed:
      return record.width == 0U && record.height == 0U && record.modifier == kModifierLinear &&
             record.code >= 1U && record.code <= 2U && (record.stride != 0U || record.size != 0U) &&
             record.presentation_revision != 0U;
    case Opcode::Failed: {
      const auto failure = static_cast<FailureCode>(record.code);
      const bool known_failure = failure == FailureCode::NotAdmitted ||
                                 failure == FailureCode::UnsupportedDescriptor ||
                                 failure == FailureCode::Import || failure == FailureCode::Layout;
      const bool layout = failure == FailureCode::Layout;
      return known_failure && record.width == 0U && record.height == 0U &&
             record.modifier == kModifierLinear && record.presentation_revision == 0U &&
             (layout ? record.stride != 0U && record.size != 0U
                     : record.stride == 0U && record.size == 0U);
    }
  }
  return false;
}
}  // namespace mmltk::controller::presentation::detail::workspace_surface_import
