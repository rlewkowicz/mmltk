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
#include "src/controller/presentation/workspace_presentation_types.h"
namespace mmltk::controller::presentation::detail {
inline constexpr std::size_t kWorkspaceMetadataByteCapacity = 16U * 1024U * 1024U + 4096U;
// The graphics transport prefixes only linear-source metadata. The ordinary
// application payload retains its complete independent capacity.
inline constexpr std::uint32_t kSamplingTag = 0x435253ffU;
struct SourceSampling final {
 std::uint32_t offset{}, pitch{}, plane{}, swap{}, bytes{}, width{}, height{}, range{};
};
struct SamplingIdentity final {
 std::uint32_t tag{}, layer{}, slot{}, reserved{};
 std::uint64_t high{}, low{}, source_high{}, source_low{}, session{}, sequence{}, publication{}, transfer{}, generation{}, revision{};
};
static_assert(std::has_unique_object_representations_v<SourceSampling> && std::has_unique_object_representations_v<SamplingIdentity>);
inline constexpr auto kSamplingEnvelopeBytes = sizeof(SourceSampling) + sizeof(SamplingIdentity);
inline constexpr auto kGraphicsMetadataByteCapacity = kWorkspaceMetadataByteCapacity + kSamplingEnvelopeBytes;
// The nested, padding-free layout is accessed as atomic words under the
// existing generation seqlock. Addresses are always slot-relative.
struct WorkspaceSourceView {
 std::uint64_t generation{}, revision{};
 std::uint32_t slot{}, offset{}, bytes{}, pitch{}, plane_bytes{}, origin_x{}, origin_y{};
 std::uint8_t layout{}, channels{}, element{}, reserved{};
 std::uint32_t initialized_begin{}, initialized_end{};
 std::uint64_t epoch{};
};
static_assert(sizeof(WorkspaceSourceView) == 64 && std::has_unique_object_representations_v<WorkspaceSourceView>);
constexpr auto kSourceWords = sizeof(WorkspaceSourceView) / sizeof(std::uint64_t);
// CLEANUP-IGNORE: This cache-line signal is a fixed shared-memory protocol, not an application layout abstraction.
struct alignas(64) WorkspaceFrameSignal final {
 // CLEANUP-IGNORE: Signal timeline fields have atomic ABI offsets unrelated to image-layout dimension sequences.
 std::uint64_t sequence_lock = 0U;
 // CLEANUP-IGNORE: Shared publication ABI fields and acceptance-control observations have independent meanings and layouts.
 std::uint64_t timeline_ready = 0U;
 std::uint64_t transfer_sequence = 0U;
 std::uint64_t layer = 0U;
 std::uint64_t content_session = 0U;
 std::uint64_t content_sequence = 0U;
 std::uint64_t presentation_revision = 0U;
 std::uint32_t content_width = 0U;
 std::uint32_t content_height = 0U;
 std::uint64_t physical_revision = 0U;
 std::uint32_t metadata_bytes = 0U;
 std::uint64_t source[kSourceWords]{};
};
inline constexpr std::size_t kWorkspaceFrameMappingBytes = sizeof(WorkspaceFrameSignal) + kWorkspaceMetadataByteCapacity;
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
[[nodiscard]] inline constexpr std::uint64_t workspace_timeline_ready(const std::uint64_t transfer_sequence) {
 constexpr std::uint64_t kMaximumTransferSequence = std::numeric_limits<std::uint64_t>::max() / 2U + 1U;
 if (transfer_sequence == 0U || transfer_sequence > kMaximumTransferSequence) throw std::overflow_error("workspace transfer sequence is out of range");
 return (transfer_sequence - 1U) * 2U + 1U;
}
inline void publish_workspace_frame_signal(WorkspaceFrameSignal* const signal, const std::uint64_t timeline_ready, const std::uint64_t transfer_sequence, const WorkspacePresentationLayer layer,
 const WorkspaceContentIdentity logical_content, const std::uint64_t presentation_revision, const std::uint32_t content_width, const std::uint32_t content_height,
 const std::uint64_t physical_revision, const std::span<const std::byte> metadata = {}, const WorkspaceSourceView& source = {}) {
 if (signal == nullptr) return;
 if (metadata.size() > kWorkspaceMetadataByteCapacity) throw std::length_error("workspace image metadata exceeds its graphics envelope");
 std::atomic_ref<std::uint64_t> sequence{signal->sequence_lock};
 static_cast<void>(sequence.fetch_add(1U, std::memory_order_seq_cst));
 // The writer owns this physical slot. Readers copy the opaque payload only
 // after winning its generation gate; custody makes the payload immutable.
 if (!metadata.empty())
  // CLEANUP-IGNORE: Opaque metadata copying and physical atomic stores have distinct effects from the later extent and revision
  // stores.
  std::memcpy(reinterpret_cast<std::byte*>(signal) + sizeof(WorkspaceFrameSignal), metadata.data(), metadata.size());
 const auto words = std::bit_cast<std::array<std::uint64_t, kSourceWords>>(source);
 for (std::size_t index = 0; index < words.size(); ++index) std::atomic_ref{signal->source[index]}.store(words[index], std::memory_order_seq_cst);
 std::atomic_ref<std::uint64_t>{signal->timeline_ready}.store(timeline_ready, std::memory_order_seq_cst);
 std::atomic_ref<std::uint64_t>{signal->transfer_sequence}.store(transfer_sequence, std::memory_order_seq_cst);
 std::atomic_ref<std::uint64_t>{signal->layer}.store(static_cast<std::uint64_t>(layer), std::memory_order_seq_cst);
 std::atomic_ref<std::uint64_t>{signal->content_session}.store(logical_content.session, std::memory_order_seq_cst);
 std::atomic_ref<std::uint64_t>{signal->content_sequence}.store(logical_content.sequence, std::memory_order_seq_cst);
 std::atomic_ref<std::uint64_t>{signal->presentation_revision}.store(presentation_revision, std::memory_order_seq_cst);
 std::atomic_ref<std::uint32_t>{signal->content_width}.store(content_width, std::memory_order_seq_cst);
 std::atomic_ref<std::uint32_t>{signal->content_height}.store(content_height, std::memory_order_seq_cst);
 std::atomic_ref<std::uint64_t>{signal->physical_revision}.store(physical_revision, std::memory_order_seq_cst);
 std::atomic_ref<std::uint32_t>{signal->metadata_bytes}.store(static_cast<std::uint32_t>(metadata.size()), std::memory_order_seq_cst);
 static_cast<void>(sequence.fetch_add(1U, std::memory_order_seq_cst));
}
}  // namespace mmltk::controller::presentation::detail
