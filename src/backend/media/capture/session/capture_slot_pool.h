#pragma once
#include "backend/media/capture/capture_types.h"
#include "backend/media/capture/status.h"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <utility>

namespace mmltk::backend::media::capture::capture_internal {
/// Read the steady clock in nanoseconds for source and transfer observations.
std::uint64_t NowNs();
/// Identifies who may read, overwrite or retire a physical frame slot.
enum class CaptureSlotPhase : std::uint8_t {
  /// Available for the hardware or USB producer to fill.
  kHardwareQueued = 0,
  /// Contains an unread publication that a newer image may displace.
  kReplaceableFilled,
  /// Checked out by a consumer for a device read.
  kH2dActive,
  /// Consumer submission awaits confirmation of its final read.
  kCompletionPending,
  /// Returned by a consumer or withdrawn before delivery and ready for recycling.
  kRequeuePending,
  /// Held by the capture owner until teardown without another queue submission.
  kOwnerRetained,
  /// Unsafe storage is being isolated while the read still counts as outstanding.
  kQuarantining,
  /// Isolated from reuse after a failed or unconfirmed transfer.
  kQuarantined,
};

/// Return the integer representation used by atomic slot transitions.
inline std::uint32_t CaptureSlotPhaseValue(const CaptureSlotPhase state) {
  return static_cast<std::uint32_t>(state);
}

/// Publishes the latest source image while tracking outstanding reads and replacement order. The
/// sole producer orders arrivals before rate or storage admission, independently of later
/// completion order.
class CaptureSlotPool final {
  /// Source identity and timestamps retained before a publication number is assigned.
  struct SourceFrame {
    /// Monotonic observation ordinal used to discard late completions.
    std::uint64_t order{};
    /// Steady-clock time in nanoseconds when the source image became usable.
    std::uint64_t received_ns{};
    /// Input timestamp in nanoseconds for the earliest contributing capture work.
    std::uint64_t ingress_ns{};

    /// Combine per-image timing with the owning session identifier.
    SourceArrival arrival(CaptureSessionIdentity identity) const noexcept {
      return {identity.session, order, received_ns, ingress_ns};
    }
  };

public:
  /// Run-wide pixel and ownership facts copied into each consumer lease.
  struct Layout {
    /// Active capture generation entitled to receive these slots back.
    CaptureSessionIdentity identity{};
    /// Decoded format, extent in bytes and row pitch for each publication.
    CaptureFormatInfo::Pixels pixels{};
    /// Full source image rectangle placed in each issued lease.
    CaptureRegion region{};
    /// Acquisition route governing access to the slot’s storage.
    CaptureTransport transport{};

    /// Build a full-frame lease layout using the negotiated format’s decoded pixels.
    static Layout for_pixels(CaptureSessionIdentity identity, const CaptureFormatInfo& format,
                             CaptureTransport transport) noexcept {
      return {
        identity, format.pixels(), {.width = format.width, .height = format.height}, transport};
    }
  };

  /// Tracks publication metadata and the resources retained for one physical buffer.
  struct Slot {
    /// Atomic ownership state controlling when the producer may write or the consumer may read.
    std::atomic<std::uint32_t> phase{CaptureSlotPhaseValue(CaptureSlotPhase::kHardwareQueued)};
    /// Optional DMA read held until checkout or withdrawal.
    frameworks::gpu::DmaImageRead retained{};
    /// Optional conversion window handed to the same reader as the published image.
    frameworks::gpu::DeviceDmaPool::Lease conversion;

    /// Get the slot’s fixed index in the pool.
    std::uint32_t index() const noexcept { return slot_index; }

    /// Read the current publication sequence for stale lease checks.
    std::uint64_t sequence() const noexcept { return publication; }

    /// Borrow the published pixel address while the slot is protected from reuse.
    const std::uint8_t* data() const noexcept { return pixels; }

  private:
    friend class CaptureSlotPool;
    /// Physical position assigned when the pool is configured.
    std::uint32_t slot_index{};
    /// Host or device address associated with the current publication.
    const std::uint8_t* pixels{};
    /// Arrival facts used to order writes that finish asynchronously.
    SourceFrame source{};
    /// Lease sequence distinguishing repeated uses of the same index.
    std::uint64_t publication{};
    /// Validated producer time in nanoseconds or zero if unavailable.
    std::uint64_t produced_ns{};
    /// Whether the image needed padding after a short transfer.
    bool short_frame{};
  };
  /// Disposition of a producer attempt to make a completed slot readable.
  enum class Publication {
    /// A new frame became available without displacing an unread one.
    Accepted,
    /// An older unread image was withdrawn in favor of this publication.
    Replaced,
    /// Outstanding reads left no admission capacity for another image.
    Occupied,
    /// A newer source arrival was already published before this completion.
    Stale,
    /// Publication failed because of a custody conflict or failed displacement.
    Failed
  };

  /// Combines the publication decision with any physical failure detail.
  struct Published {
    /// Determines whether to signal delivery or account for a drop.
    Publication outcome;
    /// Explains a failed publication, remaining successful for ordinary drop outcomes.
    Status status{};
  };

  /// Replaces the layout and resets ordering under the session's publication lock after prior reads
  /// settle.
  void configure(std::uint32_t count, Layout layout) {
    auto records = count ? std::make_unique<Slot[]>(count) : nullptr;
    for (std::uint32_t i = 0; i < count; ++i)
      records[i].slot_index = i;
    records_ = std::move(records);
    count_ = count;
    layout_ = layout;
    filled_.reset();
    checked_out_ = 0;
    source_order_ = last_published_order_ = publication_sequence_ = 0;
  }

  /// Count the allocated physical frame slots.
  std::uint32_t size() const noexcept { return count_; }

  /// Borrow the shared lease layout until the next configuration.
  const Layout& layout() const noexcept { return layout_; }

  /// Access the current slot records by span while the allocation remains stable.
  std::span<Slot> slots() const noexcept { return {records_.get(), count_}; }

  /// Access a slot by a caller-validated index without bounds checking.
  Slot& operator[](std::uint32_t i) const noexcept { return records_[i]; }

  /// Count active reads, including those still awaiting settlement.
  std::uint32_t checked_out() const noexcept { return checked_out_; }

  /// Get the source observation for an index or an empty record outside the pool.
  [[nodiscard]] SourceArrival arrival(std::uint32_t index) const noexcept {
    return index < count_ ? records_[index].source.arrival(layout_.identity) : SourceArrival{};
  }

  /// Assigns source order on the producer before rate filtering and notifies the listener even
  /// without a target slot.
  SourceArrival record_arrival(std::optional<std::uint32_t> target, std::uint64_t received_ns,
                               const SourceArrivalListener& listener,
                               std::uint64_t ingress_ns = 0) {
    const SourceFrame source{++source_order_, received_ns, ingress_ns};
    if (target)
      records_[*target].source = source;
    const auto observed = source.arrival(layout_.identity);
    if (listener)
      listener(observed);
    return observed;
  }

  /// Reports both source arrivals after unlocking and before the producer reuses the displaced
  /// slot.
  void observe_replacement(SourceReplacementListener listener, std::uint32_t displaced,
                           std::uint32_t successor) const noexcept {
    if (listener)
      listener(arrival(displaced), records_[displaced].produced_ns, records_[displaced].publication,
               arrival(successor));
  }

  /// Allow writing only to hardware-owned or requeue-pending slots.
  bool writable(std::uint32_t i) const noexcept {
    const auto phase = records_[i].phase.load(std::memory_order_acquire);
    return phase == CaptureSlotPhaseValue(CaptureSlotPhase::kHardwareQueued) ||
           phase == CaptureSlotPhaseValue(CaptureSlotPhase::kRequeuePending);
  }

  /// Under the publication lock, withdraws the unread slot and releases its reservations before any
  /// driver requeue. Publication, checkout and return share the same session mutex.
  std::optional<std::uint32_t> withdraw() noexcept {
    auto old = std::exchange(filled_, std::nullopt);
    if (old) {
      records_[*old].retained = {};
      records_[*old].conversion = {};
    }
    if (old)
      records_[*old].phase.store(CaptureSlotPhaseValue(CaptureSlotPhase::kRequeuePending),
                                 std::memory_order_release);
    return old;
  }

  /// Under the publication lock, rejects stale or occupied slots and withdraws displaced work
  /// before invoking the transport's recycling callback.
  Published publish(std::uint32_t index, std::uint64_t produced_ns, bool short_frame, auto pixels,
                    auto displace) {
    if (index >= count_ || !writable(index))
      return {Publication::Failed,
              {StatusCode::kInternalError, "capture publication has conflicting slot custody"}};
    auto& slot = records_[index];
    if (slot.source.order <= last_published_order_)
      return {Publication::Stale};
    if (!filled_ && checked_out_ >= maximum_host_reads(count_))
      return {Publication::Occupied};
    const auto* address = pixels();
    auto old = withdraw();
    if (old) {
      auto status = displace(*old);
      if (!status.ok())
        return {Publication::Failed, std::move(status)};
    }
    slot.pixels = address;
    slot.publication = ++publication_sequence_;
    slot.produced_ns = produced_ns;
    slot.short_frame = short_frame;
    last_published_order_ = slot.source.order;
    slot.phase.store(CaptureSlotPhaseValue(CaptureSlotPhase::kReplaceableFilled),
                     std::memory_order_release);
    filled_ = index;
    return {old ? Publication::Replaced : Publication::Accepted};
  }

  /// Transfers the pending publication and reservations under lock into an empty lease, returning
  /// not ready if unavailable.
  Status take(FilledCaptureSlotLease& output) {
    if (!filled_)
      return {StatusCode::kNotReady, "no filled capture slot"};
    auto& slot = records_[*filled_];
    auto expected = CaptureSlotPhaseValue(CaptureSlotPhase::kReplaceableFilled);
    if (!slot.phase.compare_exchange_strong(expected,
                                            CaptureSlotPhaseValue(CaptureSlotPhase::kH2dActive),
                                            std::memory_order_acq_rel))
      return {StatusCode::kNotReady, "filled capture slot was replaced"};
    filled_.reset();
    ++checked_out_;
    output = FilledCaptureSlotLeaseAuthority::Create(
        {.identity = layout_.identity,
         .slot = slot.slot_index,
         .sequence = slot.publication,
         .data = slot.pixels,
         .pixels = layout_.pixels,
         .region = layout_.region,
         .capture_ns = slot.source.received_ns,
         .produced_ns = slot.produced_ns,
         .arrival = slot.source.arrival(layout_.identity),
         .short_frame = slot.short_frame,
         .transport = layout_.transport},
        std::move(slot.retained), std::move(slot.conversion));
    return {};
  }

  /// Under the publication lock, decrements the outstanding read count and sets the next phase,
  /// normally pending requeue.
  void finish_read(Slot& slot, CaptureSlotPhase next = CaptureSlotPhase::kRequeuePending) noexcept {
    --checked_out_;
    slot.phase.store(CaptureSlotPhaseValue(next), std::memory_order_release);
  }

private:
  /// Owns contiguous slot records for the current configuration.
  std::unique_ptr<Slot[]> records_;
  /// Pixel and identity facts shared by all outstanding publications.
  Layout layout_{};
  /// Number of valid indices in the current allocation.
  std::uint32_t count_{};
  /// Reads that must settle before their slot can be recycled or retired.
  std::uint32_t checked_out_{};
  /// Index of the single replaceable publication, absent after checkout.
  std::optional<std::uint32_t> filled_;
  /// Counter assigned to incoming images before publication eligibility is known.
  std::uint64_t source_order_{};
  /// Newest source ordinal successfully published, guarding against reordered completions.
  std::uint64_t last_published_order_{};
  /// Counter assigned only when a publication becomes readable.
  std::uint64_t publication_sequence_{};
};
}  // namespace mmltk::backend::media::capture::capture_internal
