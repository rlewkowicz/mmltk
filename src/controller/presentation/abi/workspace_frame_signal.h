#pragma once
#include <atomic>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <cstring>
#include <stdexcept>
#include <type_traits>
#include "workspace_metadata.h"
#include "controller/presentation/workspace_presentation_types.h"

/// Shared frame publication and graphics import contracts for the workspace.
namespace mmltk::controller::presentation::detail {
/// Little-endian prefix identifying linear sampling metadata while preserving the entire
/// application payload budget.
inline constexpr std::uint32_t kSamplingTag = 0x435253ffU;

/// Packed shader parameters for reading three channels from a linear buffer.
struct SourceSampling final {
  /// Byte displacement from the binding to the first pixel.
  std::uint32_t offset{};
  /// Bytes between successive row starts, including padding.
  std::uint32_t pitch{};
  /// Byte stride between channels, or zero for interleaved pixels.
  std::uint32_t plane{};
  /// One exchanges red and blue when sampling.
  std::uint32_t swap{};
  /// Exact span through the last addressed channel byte, including internal gaps.
  std::uint32_t bytes{};
  /// Nonzero pixel count per row matching the claimed frame.
  std::uint32_t width{};
  /// Nonzero row count matching the claimed frame.
  std::uint32_t height{};
  /// Binding extent in bytes, rounding offset plus span up to four bytes.
  std::uint32_t range{};
};

/// Binds sampling parameters to the exact arena, allocation and publication claimed by the page.
struct SamplingIdentity final {
  /// Magic value distinguishing the envelope from ordinary metadata.
  std::uint32_t tag{};
  /// Presentation plane covered by the texture claim.
  std::uint32_t layer{};
  /// Mailbox position within the claimed plane.
  std::uint32_t slot{};
  /// Must be zero for the receiver to accept this envelope.
  std::uint32_t reserved{};
  /// Upper half of the destination arena capability.
  std::uint64_t high{};
  /// Lower half of the destination arena capability.
  std::uint64_t low{};
  /// Upper half of the producer allocation capability.
  std::uint64_t source_high{};
  /// Lower half of the producer allocation capability.
  std::uint64_t source_low{};
  /// Producer session owning the claimed logical content.
  std::uint64_t session{};
  /// Content number within the producer session.
  std::uint64_t sequence{};
  /// Arena revision offered to the page.
  std::uint64_t publication{};
  /// Physical read number associated with this claim.
  std::uint64_t transfer{};
  /// Nonzero generation of the borrowed source slot.
  std::uint64_t generation{};
  /// Revision of the producer grant used for sampling.
  std::uint64_t revision{};
};

static_assert(std::has_unique_object_representations_v<SourceSampling> &&
              std::has_unique_object_representations_v<SamplingIdentity>);
/// Combined byte count of the claim and packed shader parameters.
inline constexpr auto kSamplingEnvelopeBytes = sizeof(SourceSampling) + sizeof(SamplingIdentity);
/// Maximum graphics payload in bytes including the optional sampling prefix.
inline constexpr auto kGraphicsMetadataByteCapacity =
    kWorkspaceMetadataByteCapacity + kSamplingEnvelopeBytes;

/// Padding-free slot-relative source description exchanged as atomic words under the frame sequence
/// lock.
struct WorkspaceSourceView {
  /// Lease generation protecting this slot from stale reads.
  std::uint64_t generation{};
  /// Producer revision recorded when granting the read.
  std::uint64_t revision{};
  /// DMA pool index within the negotiated backing.
  std::uint32_t slot{};
  /// Byte displacement from slot start to the view.
  std::uint32_t offset{};
  /// Checked byte span needed to sample the view.
  std::uint32_t bytes{};
  /// Row stride in bytes for the source layout.
  std::uint32_t pitch{};
  /// Distance in bytes between adjacent channel planes.
  std::uint32_t plane_bytes{};
  /// Horizontal pixel origin recorded by the producer.
  std::uint32_t origin_x{};
  /// Vertical pixel origin recorded by the producer.
  std::uint32_t origin_y{};
  /// Storage arrangement governing channel addressing.
  std::uint8_t layout{};
  /// Component order used to interpret sampled color.
  std::uint8_t channels{};
  /// Scalar encoding of each source component.
  std::uint8_t element{};
  /// Set to zero when publishing a view.
  std::uint8_t reserved{};
  /// First initialized byte relative to slot start.
  std::uint32_t initialized_begin{};
  /// Exclusive initialized byte limit relative to slot start.
  std::uint32_t initialized_end{};
  /// Backing incarnation that must match the imported allocation.
  std::uint64_t epoch{};
};

static_assert(sizeof(WorkspaceSourceView) == 64 &&
              std::has_unique_object_representations_v<WorkspaceSourceView>);
/// Atomic 64-bit transfers required for one source description.
constexpr auto kSourceWords = sizeof(WorkspaceSourceView) / sizeof(std::uint64_t);

// CLEANUP-IGNORE: This cache-line signal is a fixed shared-memory protocol, not an application layout abstraction.
/// Cache-line-aligned shared header preceding the opaque metadata of one physical publication.
struct alignas(64) WorkspaceFrameSignal final {
  // CLEANUP-IGNORE: Signal timeline fields have atomic ABI offsets unrelated to image-layout dimension sequences.
  /// Odd during publication, with readers requiring the same even value before and after a
  /// snapshot.
  std::uint64_t sequence_lock = 0U;
  // CLEANUP-IGNORE: Shared publication ABI fields and acceptance-control observations have independent meanings and layouts.
  /// Odd timeline point at which the consumer can read.
  std::uint64_t timeline_ready = 0U;
  /// One-based transfer paired with the producer timeline point.
  std::uint64_t transfer_sequence = 0U;
  /// Presentation plane carrying this logical content.
  std::uint64_t layer = 0U;
  /// Session distinguishing otherwise identical frame numbers.
  std::uint64_t content_session = 0U;
  /// Logical frame number within its originating session.
  std::uint64_t content_sequence = 0U;
  /// Arena publication number used to match page receipts.
  std::uint64_t presentation_revision = 0U;
  /// Active image width in pixels within the allocation.
  std::uint32_t content_width = 0U;
  /// Active image height in pixels within the allocation.
  std::uint32_t content_height = 0U;
  /// Physical content version used to identify the underlying pixels.
  std::uint64_t physical_revision = 0U;
  /// Valid payload length immediately after the header, in bytes.
  std::uint32_t metadata_bytes = 0U;
  /// Atomic representation of the direct sampling view, zero when absent.
  std::uint64_t source[kSourceWords]{};
};

/// Required shared mapping size in bytes including full metadata storage.
inline constexpr std::size_t kWorkspaceFrameMappingBytes =
    sizeof(WorkspaceFrameSignal) + kWorkspaceMetadataByteCapacity;
static_assert(std::is_standard_layout_v<WorkspaceFrameSignal>);
static_assert(std::is_trivially_copyable_v<WorkspaceFrameSignal>);
static_assert(sizeof(WorkspaceFrameSignal) == 192U);
static_assert(alignof(WorkspaceFrameSignal) == 64U);
static_assert(offsetof(WorkspaceFrameSignal, sequence_lock) == 0U);
static_assert(offsetof(WorkspaceFrameSignal, timeline_ready) == 8U);
static_assert(offsetof(WorkspaceFrameSignal, transfer_sequence) == 16U);
static_assert(offsetof(WorkspaceFrameSignal, layer) == 24U);
static_assert(offsetof(WorkspaceFrameSignal, content_session) == 32U);
static_assert(offsetof(WorkspaceFrameSignal, content_sequence) == 40U);
static_assert(offsetof(WorkspaceFrameSignal, presentation_revision) == 48U);
static_assert(offsetof(WorkspaceFrameSignal, content_width) == 56U);
static_assert(offsetof(WorkspaceFrameSignal, content_height) == 60U);
static_assert(std::atomic_ref<std::uint64_t>::is_always_lock_free);
static_assert(std::atomic_ref<std::uint32_t>::is_always_lock_free);

/// Map one-based transfers through 2^63 to consecutive odd timeline values, throwing on zero or
/// overflow.
[[nodiscard]] inline constexpr std::uint64_t workspace_timeline_ready(
    const std::uint64_t transfer_sequence) {
  constexpr std::uint64_t kMaximumTransferSequence =
      std::numeric_limits<std::uint64_t>::max() / 2U + 1U;
  if (transfer_sequence == 0U || transfer_sequence > kMaximumTransferSequence)
    throw std::overflow_error("workspace transfer sequence is out of range");
  return (transfer_sequence - 1U) * 2U + 1U;
}

/// Publish under exclusive slot ownership for readers holding its generation gate, ignoring null
/// destinations and throwing on oversized metadata.
inline void publish_workspace_frame_signal(
    WorkspaceFrameSignal* const signal, const std::uint64_t timeline_ready,
    const std::uint64_t transfer_sequence, const WorkspacePresentationLayer layer,
    const WorkspaceContentIdentity logical_content, const std::uint64_t presentation_revision,
    const std::uint32_t content_width, const std::uint32_t content_height,
    const std::uint64_t physical_revision, const std::span<const std::byte> metadata = {},
    const WorkspaceSourceView& source = {}) {
  if (signal == nullptr)
    return;
  if (metadata.size() > kWorkspaceMetadataByteCapacity)
    throw std::length_error("workspace image metadata exceeds its graphics envelope");
  std::atomic_ref<std::uint64_t> sequence{signal->sequence_lock};
  static_cast<void>(sequence.fetch_add(1U, std::memory_order_seq_cst));
  // The writer owns this physical slot. Readers copy the opaque payload only
  // after winning its generation gate; custody makes the payload immutable.
  if (!metadata.empty())
    // CLEANUP-IGNORE: Opaque metadata copying and physical atomic stores have distinct effects from the later extent and revision
    // stores.
    std::memcpy(reinterpret_cast<std::byte*>(signal) + sizeof(WorkspaceFrameSignal),
                metadata.data(), metadata.size());
  const auto words = std::bit_cast<std::array<std::uint64_t, kSourceWords>>(source);
  for (std::size_t index = 0; index < words.size(); ++index)
    std::atomic_ref{signal->source[index]}.store(words[index], std::memory_order_seq_cst);
  std::atomic_ref<std::uint64_t>{signal->timeline_ready}.store(timeline_ready,
                                                               std::memory_order_seq_cst);
  std::atomic_ref<std::uint64_t>{signal->transfer_sequence}.store(transfer_sequence,
                                                                  std::memory_order_seq_cst);
  std::atomic_ref<std::uint64_t>{signal->layer}.store(static_cast<std::uint64_t>(layer),
                                                      std::memory_order_seq_cst);
  std::atomic_ref<std::uint64_t>{signal->content_session}.store(logical_content.session,
                                                                std::memory_order_seq_cst);
  std::atomic_ref<std::uint64_t>{signal->content_sequence}.store(logical_content.sequence,
                                                                 std::memory_order_seq_cst);
  std::atomic_ref<std::uint64_t>{signal->presentation_revision}.store(presentation_revision,
                                                                      std::memory_order_seq_cst);
  std::atomic_ref<std::uint32_t>{signal->content_width}.store(content_width,
                                                              std::memory_order_seq_cst);
  std::atomic_ref<std::uint32_t>{signal->content_height}.store(content_height,
                                                               std::memory_order_seq_cst);
  std::atomic_ref<std::uint64_t>{signal->physical_revision}.store(physical_revision,
                                                                  std::memory_order_seq_cst);
  std::atomic_ref<std::uint32_t>{signal->metadata_bytes}.store(
      static_cast<std::uint32_t>(metadata.size()), std::memory_order_seq_cst);
  static_cast<void>(sequence.fetch_add(1U, std::memory_order_seq_cst));
}
}  // namespace mmltk::controller::presentation::detail
